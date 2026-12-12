/**
 * File: src/experiments/device_bw_lat/device_bw_lat_probe.c
 * Author: Peichen Guo
 * Description:
 *   Device-side bandwidth-latency curve: how does the latency of ONE
 *   CXL.cache read change as the device's own offered load rises?
 *
 *   Design doc: doc/specs/2026-08-17-device-bw-lat-ds.zh.md.
 *   Results owner: doc/opened_issues/device_bw_lat/README.md.
 *
 *   THE INSTRUMENT, IN ONE PARAGRAPH. The traffic generator holds two
 *   independent engines whose issue mode is per-engine (it rides in the
 *   CONFIG_Pn command packet, traffic_generator_csr.sv:322). Port 0 runs
 *   open-loop under a TGEN_RATE cap and IS the load. Port 1 runs
 *   TGEN_MODE_SERIALIZE — one outstanding request, ever — and is the victim.
 *   A serialized engine's throughput is the reciprocal of its latency, so the
 *   victim's latency comes straight out of that port's own AR_FIRE counter:
 *
 *       victim latency = delta BAT_CYCLES / delta P1_AR_FIRE   [PLD cycles]
 *
 *   No joint counter, no second instrument, no host clock.
 *
 *   WHY THE LOAD ONLY NEEDS ONE PORT. Every device row here uses the
 *   allocating RdShared hint, and the DCOH's allocation path clamps it far
 *   below one engine's structural ceiling: 127 Mops/s to host DRAM and
 *   266 Mops/s to HDM, against 398 Mops/s of AXI handshake
 *   (doc/opened_issues/bandwidth/source_located_curves.md). The same document
 *   measures the two-port arm at x1.00 of the one-port arm, with ~82 % ar_stall
 *   on both. So giving port 1 to the victim costs no bandwidth range at all —
 *   which is the whole reason this shape is affordable.
 *
 *   WHY THE CURVE IS A WINDOWED MEAN AND NOT A PER-OP DISTRIBUTION. The TGEN
 *   self-report trace is unusable under load: the ring is 1024 beats with
 *   `drop on full` and no overflow counter (traffic_generator.sv:426), it has
 *   no address filter to sample with, and a two-port start under a running
 *   trace is refused outright (traffic_generator_axi.sv:270). So a ladder
 *   sample is one BSTAT shutter pair — about 12 us of MMIO, a few tens of
 *   victim ops — and the reported p50/p95 are percentiles OF THOSE WINDOW
 *   MEANS. Averaging inside a window flattens the tail, so the p95 is a lower
 *   bound on the per-op p95. That is a property of the bitstream, not a choice;
 *   it is repeated in the README's blind spots and must reach any caption.
 *
 *   THE DECOMPOSITION, ADDED 2026-08-18, AND WHAT IT DOES NOT CHANGE. The
 *   curve above says one HDM read costs 559 ns unloaded and 7111 ns at the
 *   device's ceiling; it does not say where the extra 6.5 us goes. Two opt-in
 *   instruments answer that, and neither touches the curve — with
 *   --cha-group none and no --trace-rates this program behaves exactly as it
 *   did when the frozen curves were taken.
 *
 *     --cha-group   a CHA PMON group sampled around every cell: how long the
 *                   device's request sits in the HOST's TOR, and how often it
 *                   is bounced at the CHA door. The device enters through PRQ,
 *                   which host cores cannot use, so these columns need no
 *                   ambient subtraction — but both engines share that queue,
 *                   so a loaded cell's residency is the aggregate device
 *                   figure, never the victim's alone.
 *
 *     --trace-rates extra cells that time ONE victim read from the device's
 *                   own frames: issue -> media AR -> media R -> complete, all
 *                   on the shared 48-bit timer. The media leg survives under
 *                   load because the HDM monitor has a hardware address filter
 *                   and the victim owns its own PA range; the outer two legs
 *                   need the TGEN frame and so exist only on the solo cell.
 *                   The victim is paced there, which makes ITS windowed
 *                   latency columns meaningless and they are left zero — see
 *                   run_traced_cell() for why pacing does not touch t0..t3.
 */

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <immintrin.h>

#include "exp.h"
#include "platform/plat_samples.h"
#include "platform/plat_cli.h"
#include "platform/plat_report.h"
#include "platform/plat_cpu.h"
#include "platform/plat_stats.h"
#include "platform/plat_pmon_cha.h"
#include "platform/plat_pmon_sampler.h"
#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_host.h"
#include "bandwidth/bw_pmon.h"
#include "platform/plat_msr.h"   /* TOR_UMASK_* / TOR_XTRA_* for the opcode-filtered CHA groups */
#include "device/traffic_generator.h"
#include "device/hdm_discover.h"
#include "device/hdm_drain.h"
#include "device/hdm_monitor.h"   /* HDM_PH_* phase enum */
/* The host-side interferer is the home_interference pool, linked in rather
 * than reimplemented: it already does wave-paced touch+flush at a commanded
 * GiB/s and already owns the behind/inwin/ahead window semantics. The only
 * thing it needs from this probe is a victim cursor, and this probe already
 * counts the victim's ARs once per sampling window. */
#include "../home_interference/hi_chain.h"     /* HI_LINES_PER_BLOCK, HI_LINE */
#include "../home_interference/hi_flush.h"     /* hi_flush_init               */
#include "../home_interference/hi_interf.h"
#include "../home_interference/hi_plan.h"      /* hi_group_t, HI_GROUP_NAMES  */

/* ------------------------------------------------------------------ */
/* Constants                                                           */
/* ------------------------------------------------------------------ */

#define DBL_MAX_RATES     32
#define DBL_MAX_WINDOWS   200000
#define DBL_CELL_MAX_MS   5000      /* 32-bit task counters wrap at 10.7 s */
#define DBL_SAMPLE_TMO_MS 10u

/* A window is dropped when the victim fired fewer than this many ARs: the
 * ratio delta_cycles/delta_ar is a per-op mean, and under four ops one slow op
 * moves it more than the queue does. */
#define DBL_WIN_MIN_VICTIM_AR 4

/* ... or when the antagonist's issue rate in that window differs from the
 * cell's own median by more than this. That is the "not in steady state"
 * gate: it catches the launch ramp, the antagonist's final drain, and any
 * host-side hiccup that stalled the sampling loop. */
#define DBL_WIN_STEADY_TOL 0.20

/* The iMC CAS witness is a socket-wide counter, so "CAS per device op" only
 * discriminates DRAM from host LLC once the device's stream is most of what
 * the socket is doing. One million ops is ~64 MiB of device reads inside a
 * ~40 ms cell — an order of magnitude above this box's idle CAS rate. Below
 * it the ratio is recorded and ignored. */
#define DBL_IMC_GATE_MIN_OPS 1000000ull

/* --hit (path1): the device's working set is held INSIDE its own cache, so the
 * question becomes what a DCOH HIT costs under load rather than what a miss
 * costs.
 *
 * Capacity is 256 KiB -- 4096 lines, 4-way, 1024 sets, two slices x 128 KB
 * (IP User Guide p14, confirmed by measurement in
 * doc/opened_issues/bandwidth/dcoh_hit.md).  The 192 KiB cap is not a round
 * fraction: 192 KiB is 3072 lines, and a contiguous 3072-line walk lands
 * exactly 3 lines in each of the 1024 sets -- three of the four ways, evenly,
 * with one way spare in every set.  4096 lines would fill all four with no
 * slack anywhere, so a single stray allocation or a set-index quirk would
 * start evicting the working set.
 *
 * THE ORDER OF THE CELL IS THE MEASUREMENT.  cas/op ~ 0 does NOT by itself
 * mean "the device hit its own cache": a device miss served from the host LLC
 * reads ~0 too, and the iMC counter cannot tell them apart.  What separates
 * them is doing the flush FIRST and the warm pass SECOND:
 *
 *   1. clflush the whole buffer  -> host copies gone, device copies gone
 *   2. one WARM device pass      -> the device caches it; the host, which
 *                                   never touches the buffer again, does not
 *   3. the MEASURED pass         -> the host provably holds nothing, so a
 *                                   cas/op of ~0 can only be the DCOH
 *
 * That is why --hit REQUIRES the per-rep flush and refuses --no-flush. */
#define DBL_HIT_WS_MAX      (192ull << 10)   /* 3/4 of the 256 KiB DCOH cache */
/* THE HIT GATE IS THE WARM/MEASURED RATIO, NOT cas/op.
 *
 * cas/op cannot do this job here and the reason is arithmetic, not policy: a
 * --hit cell is one victim pass over a cache-sized region, ~2500 ops, which is
 * 400x below DBL_IMC_GATE_MIN_OPS.  Below that the socket-wide counter is
 * ambient traffic divided by a tiny denominator -- the first hardware cell
 * read 198.8 cas/op while provably hitting -- so the iMC gate is inert in
 * BOTH directions and cannot be inverted into anything useful.
 *
 * What does work is already in the cell: the WARM pass runs on a just-flushed
 * buffer, so it is a guaranteed MISS, and the measured pass follows it on the
 * same lines through the same engine.  Their ratio needs no host counter and
 * no assumption about ambient load.  First hardware cell, d__s0dram: warm
 * 837 ns/op, measured 271 ns/op, ratio 0.32.  A measured pass that also
 * missed would sit at ~1.0. */
#define DBL_HIT_RATIO_MAX   0.70   /* measured/warm above this => not a hit */

/* Host-interferer limits. 64 cpus is one full socket's physical cores on this
 * box with room to spare; the pool itself caps at whatever --interf-threads
 * says and refuses a shorter cpu list. */
#define DBL_MAX_ICPU 64

/* Interferer settle between release and the device launch. Long enough for the
 * wave pacer to reach its commanded rate and for the ahead sweeper to fill its
 * Wa-block head start; short against a 40-215 ms cell. */
#define DBL_INTERF_SETTLE_US 20000u

#define DBL_CSV_HEADER \
    "row,target,rep,cell,rate_mops_target,cell_ms," \
    "bw_total_gb_s,bw_antag_gb_s,achieved_mops," \
    "lat_p50_ns,lat_p95_ns,lat_mean_ns,lat_min_ns,lat_max_ns,lat_little_ns," \
    "win_total,win_kept,win_merge_med,win_drop_tail,win_drop_no_antag,win_drop_unsteady," \
    "p0_ar_valid,p0_ar_stall,p0_ar_fire,p1_ar_fire," \
    "rd_inflight_acc,rd_inflight_max,inflight_underflow," \
    "imc_cas_rd,imc_cas_rd_per_op,agg_status,p0_status,p1_status," \
    "cycles_ovfl,identities_ok,valid,invalid_reason," \
    "interf_group,interf_target_gib_s,interf_achieved_gib_s," \
    "interf_skipped,interf_overruns," \
    "cha_group,cha_s0_ev0,cha_s0_ev1,cha_s0_ev2,cha_s0_ev3," \
    "cha_s1_ev0,cha_s1_ev1,cha_s1_ev2,cha_s1_ev3," \
    "traced,trace_vic_mops,hdm_ar,hdm_r,hdm_aw,hdm_b,hdm_cov," \
    "media_p50_ns,media_p25_ns,media_p75_ns,media_n,media_unmatched," \
    "tgen_iss,tgen_done,pre_p50_ns,post_p50_ns,total_p50_ns,cap_lost," \
    "warm_lat_p50_ns," \
    "hold_covered_lines,hold_overruns,hold_done_block,redirty_lines," \
    "imc_cas_rd_per_swept," \
    "p1_ar_valid,p1_ar_stall,p1_ar_fire_bat,bat_cycles,adm_identity_ok,victim_hint," \
    "press_mode,press_k,press_cover,press_lead_min_b,press_lead_end_b"

/* ------------------------------------------------------------------ */
/* Rows                                                                */
/* ------------------------------------------------------------------ */

/* THE path1 v3 ROWS, ADDED 2026-08-20 (spec:
 * doc/specs/2026-08-20-path1-l2-forward-bwlat-ds.zh.md §2, §3.5).  d1_interD
 * and d1_interCD ask the device-side twin of the host question: what does ONE
 * CXL.cache read cost when the line is dirty in a HOST core's L2 instead of in
 * memory, as a function of how much of the same traffic the device is already
 * doing?  Three pieces, all declared here rather than on the command line:
 *
 *   holder_cpus   an ahead_wr sweep (hi_interf with the sweeper cap lifted),
 *                 slaved to the victim's AR cursor, so every line port 1
 *                 reaches was just written by one of those cores.
 *   redirty_cpus  the PRESSURE side.  Port 0 wraps a small active set, and
 *                 these cores loop stores over it so each device read costs a
 *                 forward (or a writeback plus a refetch -- ds §3.5 says the
 *                 two existing measurements DISAGREE about which, and G6
 *                 decides it).  Without them the set would be host-M once and
 *                 the pressure would be a fixed floor instead of a ladder.
 *   poll_cpu      the host thread that polls BSTAT and publishes the cursor.
 *                 It must NOT sit on the holder socket: v2 measured it adding
 *                 5 ns when it landed on the probe's own core (path1 log.md
 *                 §7).
 *
 * CPU MAP: S0 is physical cores 0-31 (SMT 64-95), S1 is 32-63 (SMT 96-127).
 * The device and its HDM are on S1, so d1_interD holds the line NEAR the
 * device and d1_interCD holds it across UPI. */
typedef struct {
    const char *name;       /* row tag, also the CSV key                    */
    const char *target;     /* human target description                     */
    int         hdm;        /* 1 = allocate on the HDM node, set target_hdm */
    int         node;       /* NUMA node for host-attached rows; -1 for HDM */
    int         d2h_bypass; /* 1 = device bias (HDM only)                   */
    /* ---- path1 v3 only; 0 / NULL / -1 on every d__ row ---------------- */
    int         l2f;
    const char *holder_cpus;
    const char *redirty_cpus;
    const char *interf_cpus;
    int         poll_cpu;
    /* ---- GDir bw-lat only; 0 on every other row --------------------- */
    int         gdir;
} dbl_row_t;

static const dbl_row_t DBL_ROWS[] = {
    { "d__s1dram", "host DRAM node 1 (device socket)", 0,  1, 0,
      0, NULL, NULL, NULL, -1, 0 },
    { "d__s0dram", "host DRAM node 0 (remote socket)", 0,  0, 0,
      0, NULL, NULL, NULL, -1, 0 },
    { "d__hdm_hb", "device HDM, host bias",            1, -1, 0,
      0, NULL, NULL, NULL, -1, 0 },
    { "d__hdm_db", "device HDM, device bias",          1, -1, 1,
      0, NULL, NULL, NULL, -1, 0 },
    { "d1_interD",  "host DRAM node 1, held M by S1 cores", 0, 1, 0,
      1, "40-59", "32-39", "60-63",  4, 0 },
    { "d1_interCD", "host DRAM node 0, held M by S0 cores", 0, 0, 0,
      1, "8-27",  "0-7",   "28-31", 36, 0 },
    /* THE GDir bw-lat ROWS, ADDED 2026-08-21 (spec:
     * doc/specs/2026-08-21-gdir-bwlat-ds.zh.md §3.1).  The device twin of
     * gdir_intraC / gdir_interC: what does ONE device read of a line NOBODY
     * holds -- home reads the directory and the media -- cost as a function of
     * how much of the same traffic the device is already doing?
     *
     * NO HOLDER POOL and no re-dirty pool: that is what makes it GDir rather
     * than d1_*.  What is new is the PRESSURE's address space (--press-mode):
     *   unrel   port 0 on its own disjoint region.  UNCHANGED from d__s1dram /
     *           d__s0dram, which is why ds §3.2 salvages the 2026-08-20 p2
     *           `none` runs as this mode's curve instead of re-measuring it.
     *   shared  port 0 walks PORT 1's OWN REGION, a fixed lead ahead of it,
     *           with a STRIDE.  Port 0 is configured once per cell and cannot
     *           chase a cursor, so the lead is held by arithmetic rather than
     *           by feedback: stride k x 64 B at 1/k of the probe's own issue
     *           rate makes both cursors advance through the address space at
     *           the same speed, and coverage is exactly 1/k.  The lead is
     *           MEASURED per window from the two AR counts and gated. */
    { "gdir_interD",  "host DRAM node 1 (cold read, device pressure)", 0, 1, 0,
      0, NULL, NULL, NULL, -1, 1 },
    { "gdir_interCD", "host DRAM node 0 (cold read, device pressure)", 0, 0, 0,
      0, NULL, NULL, NULL, -1, 1 },
    { NULL, NULL, 0, 0, 0, 0, NULL, NULL, NULL, -1, 0 }
};

/* Runtime CHA groups (not in BW_PMON_GROUPS): the opcode-filtered PRQ pairs. */
#define DBL_CHA_RT_INS 1000   /* prq_opc:     4 x TOR_INSERTS.PRQ_NON_IOSF, one opcode each   */
#define DBL_CHA_RT_OCC 1001   /* prq_opc_occ: TOR_OCCUPANCY + TOR_INSERTS on opcode[0], +ctl */
static plat_cha_sampler_evt_t g_cha_rt_evt[4];
static char g_cha_rt_name[4][40];

static int dbl_parse_opc_list(const char *s, unsigned *out, int max)
{
    int n = 0;
    while (*s && n < max) {
        char *end;
        unsigned long v = strtoul(s, &end, 16);
        if (end == s || v > 0x7FF) return -1;
        out[n++] = (unsigned)v;
        s = end;
        if (*s == ',') s++;
        else if (*s) return -1;
    }
    return n;
}

static const dbl_row_t *dbl_row_find(const char *name)
{
    int i;
    for (i = 0; DBL_ROWS[i].name; i++)
        if (!strcmp(DBL_ROWS[i].name, name)) return &DBL_ROWS[i];
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Config                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *bdf;
    const char *row_name;
    const char *rates_s;
    const char *hint_s;
    const char *victim_hint_s;   /* --victim-hint: inherit | nc | shared (ds 2026-08-21 §2) */
    /* ---- GDir bw-lat (ds 2026-08-21 §2.3) --------------------------- */
    const char *press_mode_s;    /* unrel | shared                        */
    int         press_lead_lines;
    double      probe_mops;      /* 0 = self-calibrate from the `off` cell */
    int         gdir;            /* resolved from the row                 */
    int         press_shared;    /* resolved from --press-mode            */
    int         reps;
    double      duration_s;
    long long   ws_bytes;
    double      victim_frac;
    int         max_windows;
    int         pin_uncore;
    int         hdm_smoke;
    int         no_flush;
    int         hit;          /* --hit: path1, the DCOH-resident corner */
    /* --host-hold <bw_host setup string>: before every cell, k HOST cores are
     * made to hold the device's whole working set in a NAMED host cache level
     * (host_dirty_split:k:cpus -> core-private L1/L2 by slice size;
     * host_llc_split:k:cpus -> clean LLC).  The device then reads lines that
     * live in a host cache instead of in DRAM, which is the path1 question for
     * the two device panels: what does a device read cost when the host, not
     * memory, is the source?  NULL/"none" leaves every earlier run unchanged.
     *
     * It is a DIFFERENT measurement from --hit.  --hit holds the set in the
     * DEVICE's own 256 KiB DCOH cache and never involves a host core; this
     * holds it in the HOST's hierarchy and requires a non-allocating hint so
     * the device does not quietly take a copy and start answering itself. */
    const char *host_hold;
    int         host_hold_on;   /* resolved */
    int         allow_dimma1_risk;
    int         allow_hdm_db_nc_risk;

    /* Host-side interferer (default off: --interf-group none reproduces the
     * pre-2026-08-18 behaviour byte for byte, which is what the frozen
     * no-interference curves were taken with). */
    const char *interf_group_s;
    const char *interf_cpus_s;
    double      interf_target;    /* GiB/s, aggregate over the pool          */
    int         interf_threads;
    long long   interf_bytes;     /* the unrel_* arena                       */
    int         wb_blocks;
    int         w_in_blocks;
    int         wa_blocks;

    /* ---- path1 v3 (ds §2, §3.1, §3.5) -------------------------------- */
    const char *holder_cpus_s;
    const char *redirty_cpus_s;
    int         poll_cpu;
    long long   press_bytes;      /* port 0's wrapping active set           */

    /* CHA PMON group sampled around every cell (default none: the frozen
     * no-interference curves were taken with no CHA sampler at all). */
    const char *cha_group_s;

    /* Per-op media trace (default off, HDM rows only). */
    const char *trace_rates_s;
    double      trace_vic_mops;
    double      trace_secs;
    int         trace_cap;
    int         trace_window_lines;   /* 0 = one linear pass */
    int         trace_tgen_load;      /* drain the TGEN frame under load too */

    /* resolved */
    const dbl_row_t *row;
    uint8_t     hint4;
    uint8_t     victim_hint4;       /* port 1's hint; == hint4 unless --victim-hint */
    /* E8c.  Which port issues WRITES.  The 4-bit hint alone cannot say -- the
     * read and write families share values -- so the direction rides beside
     * it and lands in tgen_config_t.is_write, which is what sets
     * cache_hint[4]. */
    int         press_write;        /* port 0 */
    int         victim_write;       /* port 1 */
    const char *victim_hint_word;   /* "nc" / "shared" / "owned", for the CSV    */
    double      rates[DBL_MAX_RATES];
    int         nrates;
    int         node;          /* the node the buffer actually came from    */
    int         hdm_node;      /* discovered, -1 if none                    */
    hi_group_t  interf_group;
    int         icpu[DBL_MAX_ICPU];
    int         nicpu;
    int         cha_gid;       /* bw_pmon_group_t, or BW_PMON_NONE          */
    /* --cha-group prq_opc:<hex,..> / prq_opc_occ:<hex> (admission-split ds
     * s13, 2026-08-21): the opcodes ride in the group string because the
     * option table is being appended to by another line of work and a new
     * positional slot would collide.  cha_gid takes DBL_CHA_RT_* and the
     * event table is built at sampler start. */
    unsigned    cha_opc[4];
    int         n_cha_opc;
    unsigned    cha_opc_en;    /* xtra match-enable bits: 0x600 both (prq_opc),
                                * 0x200 MATCH_OPC only (prq_opcM), 0x400
                                * PREMORPH_OPC only (prq_opcP) */
    double      trace_rates[DBL_MAX_RATES];
    int         ntrace_rates;
    /* ---- path1 v3 resolved ------------------------------------------- */
    int         l2f;
    int         hcpu[DBL_MAX_ICPU], nhcpu;   /* the holder pool            */
    int         rcpu[DBL_MAX_ICPU], nrcpu;   /* the re-dirty pool          */
    double      holder_share_kib;
} cfg_t;

/* The ladder is per-engine Mops/s, with two named points that are not rates:
 *   "0"   — TGEN_RATE 0, which the RTL defines as UNPACED. The top of the
 *           ladder, not the bottom.
 *   "off" — no antagonist at all, stored as DBL_RATE_OFF. This is the
 *           zero-load anchor the whole curve is read against, and it needs its
 *           own token precisely because 0 already means the opposite. */
#define DBL_RATE_OFF (-1.0)

static int parse_rates(const char *s, double *out, int max)
{
    int n = 0;
    const char *p = s;

    while (*p && n < max) {
        char *end;
        double v;
        while (*p == ' ' || *p == ',' || *p == '\t') p++;
        if (!*p) break;
        if (!strncmp(p, "off", 3)) {
            out[n++] = DBL_RATE_OFF;
            p += 3;
            continue;
        }
        v = strtod(p, &end);
        if (end == p) return -1;
        if (v < 0.0) return -1;
        out[n++] = v;
        p = end;
    }
    return n;
}

/* A ONE-WORD status for the CSV. tgen_status_str() is written for humans and
 * returns things like "stopped (graceful STOP_BOTH, drained)" — the comma in
 * that string silently turns a 37-column row into a 41-column one, and the
 * reader does not fail, it misaligns. Diagnostics keep the long form; the CSV
 * gets this. */
static const char *dbl_status_word(tgen_status_t st)
{
    switch (st) {
    case TGEN_STATUS_INVALID: return "invalid";
    case TGEN_STATUS_SUCCESS: return "success";
    case TGEN_STATUS_STOPPED: return "stopped";
    case TGEN_STATUS_REFUSED: return "refused";
    default:                  return "error";
    }
}

static uint8_t parse_hint(const char *s)
{
    if (!strcmp(s, "nc"))     return TGEN_HINT_RD_NC;
    if (!strcmp(s, "shared")) return TGEN_HINT_RD_SHARED;
    if (!strcmp(s, "owned"))  return TGEN_HINT_RD_OWNED;
    /* E8c: the three WRITE intents.  Same 4-bit field, plus cache_hint[4],
     * which is what dbl_hint_is_write() below reports separately -- the two
     * have to travel together into tgen_config_t (traffic_generator.c's
     * tgen_pack_hint_reg ORs the write bit in from cfg->is_write, not from the
     * hint value). */
    if (!strcmp(s, "wr_nc"))      return TGEN_HINT_WR_NC;       /* WOWrInvF  */
    if (!strcmp(s, "wr_owned"))   return TGEN_HINT_WR_OWNED;    /* RdOwnNoData */
    if (!strcmp(s, "wr_nc_push")) return TGEN_HINT_WR_NC_PUSH;  /* ItoMWr    */
    return 0xFFu;
}

/* Is this --hint / --victim-hint name a WRITE?  The 4-bit hint values overlap
 * between the read and write families (TGEN_HINT_RD_NC and TGEN_HINT_WR_NC are
 * both 0), so the direction cannot be recovered from parse_hint()'s return
 * value and has to be carried beside it. */
static int dbl_hint_is_write(const char *s)
{
    return !strcmp(s, "wr_nc") || !strcmp(s, "wr_owned")
        || !strcmp(s, "wr_nc_push");
}

/* E8c: a device write's payload.  Copied from bw_tgen.c's BW_WR_PATTERN /
 * BW_WR_PATTERN_DELTA so a beat that lands in DRAM identifies the request that
 * wrote it, and so the two device-write instruments in this tree write the
 * same thing. */
#define DBL_WR_PATTERN       0xA5A5A5A5A5A5A5A5ull
#define DBL_WR_PATTERN_DELTA 0x40ull

/* ------------------------------------------------------------------ */
/* One cell                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t cycles;
    uint64_t p1_ar;
    uint64_t p0_ar;
} dbl_win_t;

/* CHA counters bracketing one cell. Cumulative totals, per socket, per slot;
 * the caller subtracts.
 *
 * NO WORK-MINUS-IDLE PASS HERE, and the reason is the queue this probe
 * watches. The host breakdown needs one because its IA counters mix the
 * victim with every other core on the socket. PRQ does not: a host core
 * cannot insert into it, so with the device parked the device slots read
 * essentially zero and there is no ambient term to subtract. What the delta
 * DOES still mix is the victim's own requests with the antagonist's — both
 * are device PRQ traffic — so a loaded cell's residency is the aggregate
 * device figure and never the victim's alone. That limit is real and belongs
 * in every sentence quoting these columns. */
typedef struct {
    uint64_t v[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS];
    int ok;
} dbl_cha_t;

static void cha_read(plat_cha_sampler_t *s, dbl_cha_t *out)
{
    memset(out, 0, sizeof(*out));
    if (!s) return;
    plat_cha_sampler_read_now(s, out->v);
    out->ok = 1;
}

typedef struct {
    /* raw. The d_* deltas are over the KEPT windows only, never over the whole
     * batch: x and y must come from the same set of windows or the published
     * point pairs a steady-state latency with a ramp-inclusive bandwidth. */
    double   cell_ms;
    uint64_t d_cycles, d_p0_ar, d_p1_ar;
    uint64_t rd_acc, rd_max, underflow;
    uint64_t p0_ar_valid, p0_ar_stall;
    /* admission split (ds 2026-08-21 §5.1): port 1's own AR-channel counters
     * and the batch clock, ALL from the same end-of-batch snapshot so the
     * ratios share one frame.  *_bat = whole batch, ramp and tail included;
     * d_p1_ar above is the kept-window delta and is NOT the same number. */
    uint64_t p1_ar_valid, p1_ar_stall, p1_ar_fire_bat, bat_cycles;
    int      adm_identity_ok;   /* p1_ar_valid == p1_ar_stall + p1_ar_fire_bat */
    uint64_t imc_cas_rd;
    tgen_batch_result_t br;
    int      identities_ok;
    char     ident_why[128];

    /* derived */
    double   bw_total_gb_s, bw_antag_gb_s, achieved_mops;
    double   lat_p50, lat_p95, lat_mean, lat_min, lat_max, lat_little;
    double   warm_lat_p50;   /* --hit: the preceding flushed (miss) pass */
    /* path1 v3 (ds §3.1, §3.5).  0 on every other row. */
    double   rate_mops;      /* the cell's own rung, for the ds §5 G6 gate */
    uint64_t hold_covered;   /* holder lines that landed before the victim */
    uint64_t hold_over;      /* holder blocks the victim reached first     */
    uint64_t hold_done;      /* highest block EVERY holder finished        */
    uint64_t redirty_lines;  /* stores the re-dirty pool issued            */
    /* iMC read CAS per line the HOLDER POOL SWEPT -- the ds §5 G6 witness in
     * the only normalisation that works on these rows.  See judge_cell(). */
    double   imc_cas_rd_per_swept;
    double   imc_cas_rd_per_op;
    /* ---- GDir `shared` (ds 2026-08-21 §2.3).  0 on every other row/mode. --
     * press_k is the coverage denominator: port 0 strides k lines, so it
     * touches exactly 1/k of the lines port 1 will read, each at most once.
     * The two leads are the WITNESS that it stayed ahead -- computed from the
     * two AR counters, which the sampling loop already reads, so they cost no
     * extra MMIO.  A negative min lead means port 0 fell behind port 1 and the
     * cell measured a third party touching lines the probe had ALREADY read,
     * which is a different experiment (and the one `behind` already answered). */
    int      press_k;
    double   press_cover;      /* 1/k while the lead held, else 0          */
    long long press_lead_min;  /* bytes; < 0 = fell behind                 */
    long long press_lead_end;  /* bytes at the last window                 */
    int      win_total, win_kept, drop_few_ar, drop_no_antag, drop_unsteady;
    double   win_merge_med;   /* raw shutter pairs per measured window */
    int      valid;
    char     why[288];

    /* CHA PMON net over the cell, per socket, per group slot. Which counter
     * each slot is depends on --cha-group and is named in the cha_group
     * column; nothing here interprets them. */
    int      cha_ok;
    uint64_t cha[2][CHA_MON_MAX_EVENTS];

    /* Per-op media trace. Zero on a normal cell; `traced` says which. */
    int      traced;
    double   trace_vic_mops;
    uint64_t hdm_ar, hdm_r, hdm_aw, hdm_b, cap_lost;
    uint64_t tgen_iss, tgen_done;
    double   hdm_cov;         /* AR beats captured / victim ARs the device fired */
    double   media_p50, media_p25, media_p75;   /* HDM AR -> R, ns          */
    unsigned media_n, media_unmatched;
    double   pre_p50, post_p50, total_p50;      /* TGEN-framed, solo only   */
    unsigned sweeps;          /* cyclic-window passes completed           */
    uint64_t sweep_ops;       /* ops summed over those passes             */
} dbl_cell_t;

static void cha_delta(const dbl_cha_t *a, const dbl_cha_t *b, dbl_cell_t *c)
{
    if (!a->ok || !b->ok) return;
    for (int k = 0; k < 2 && k < PLAT_CHA_SAMPLER_MAX_SOCKETS; k++)
        for (int e = 0; e < CHA_MON_MAX_EVENTS &&
                        e < PLAT_CHA_SAMPLER_MAX_EVENTS; e++)
            c->cha[k][e] = b->v[k][e] - a->v[k][e];
    c->cha_ok = 1;
}

/* The three counters a sampling window needs. Keeping the list here (rather
 * than at the call site) is what makes the window cost visible: three counters
 * is 8 MMIO round trips, and every entry added to it lengthens the window and
 * therefore flattens the reported tail. */
static int dbl_win_idx[3];

/* E8c: A WRITE TASK FIRES NO AR.  The victim's latency is
 * delta BAT_CYCLES / delta P1_<channel>_FIRE, and the channel is AR for a read
 * and AW for a write -- counting AR on a write cell would divide by zero and
 * report an infinite latency rather than failing.  Each port picks its own
 * channel, because --hint and --victim-hint can differ in direction.
 *
 * NO BARRIER, so no factor of two.  db_dev_run_write() (dram_bwlat/db_dev.c)
 * follows each write with a TGEN_HINT_EXT_BARRIER task and therefore has to
 * halve its AW count (dram_rw_bwlat_probe.c:2022).  Port 1 here is
 * TGEN_MODE_SERIALIZE -- one outstanding request, ever -- so the completion
 * boundary is already the request itself and delta cycles / delta aw_fire is
 * the round trip.  What that round trip ENDS at is the B response reaching the
 * generator, not the data reaching DRAM (device_bw_ceiling/README.md). */
static void dbl_win_idx_init_dirs(int p1_write, int p0_write)
{
    dbl_win_idx[0] = TGEN_BSTAT_BAT_CYCLES;
    dbl_win_idx[1] = tgen_bstat_idx(1, p1_write ? TGEN_BSTAT_CH_AW
                                                : TGEN_BSTAT_CH_AR,
                                    TGEN_BSTAT_FIRE);
    dbl_win_idx[2] = tgen_bstat_idx(0, p0_write ? TGEN_BSTAT_CH_AW
                                                : TGEN_BSTAT_CH_AR,
                                    TGEN_BSTAT_FIRE);
}

static void dbl_win_idx_init(void)
{
    dbl_win_idx_init_dirs(0, 0);
}


static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static int cmp_dbl(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/*
 * Run one cell and fill @out.
 *
 * @antag_lines / @victim_lines are the two DISJOINT regions of the buffer, in
 * lines, starting at @antag_pa / @victim_pa. They must not overlap: with an
 * allocating hint a victim walking the antagonist's lines would measure a
 * device-cache hit, not this path.
 */
/* ------------------------------------------------------------------ */
/* The victim cursor, and the host interferer                          */
/* ------------------------------------------------------------------ */

/*
 * THE CURSOR. The device victim walks victim_pa + i*64 strictly sequentially,
 * one pass, one outstanding request (TGEN_MODE_SERIALIZE), so its position is
 * exactly its AR-fire count -- and this probe already reads that count once
 * per sampling window (dbl_win_idx[1]). Publishing it costs no extra MMIO.
 *
 * That is the whole reason a behind/inwin interferer is implementable against
 * a device victim at all: the device cannot publish an address, but it does
 * not need to, because its address order is fixed and its progress is already
 * on the host's side of the link.
 *
 * Resolution: the cursor advances one block per HI_LINES_PER_BLOCK (32768)
 * ARs, i.e. per 2 MiB. At the zero-load anchor the victim covers a block in
 * ~7 ms and the sampling window is ~11 us, so the published value trails the
 * truth by well under a block. At the loaded end it is finer still.
 */
static _Atomic uint64_t g_vic_cur_block;

/* The prefetch bracket, for the INTERFERER cores only.
 *
 * This probe never needed one: its only actor was the FPGA, which no host
 * prefetcher can help. A host thread pool streaming the same memory is a
 * different matter -- CLAUDE.md's rule ("disable the HW prefetchers for every
 * sequential-access bandwidth measurement", 0x2f not 0xf) applies to it, and
 * a prefetch-assisted interferer would deliver more home traffic than its
 * commanded GiB/s claims.
 *
 * Dedupe matters: disabling an already-disabled cpu twice records the
 * disabled value as that cpu's "original" and leaves prefetchers OFF after
 * exit -- machine state that outlives the process. */
#define DBL_MAX_PF DBL_MAX_ICPU
static int       g_pf_cpu[DBL_MAX_PF];
static long long g_pf_orig[DBL_MAX_PF];
static int       g_pf_n;

static void dbl_prefetch_disable(const int *cpus, int n)
{
    for (int i = 0; i < n && g_pf_n < DBL_MAX_PF; i++) {
        int dup = 0;
        for (int j = 0; j < g_pf_n; j++) if (g_pf_cpu[j] == cpus[i]) dup = 1;
        if (dup) continue;
        long long prior = plat_cpu_prefetch_disable(cpus[i]);
        if (prior < 0) continue;
        g_pf_cpu[g_pf_n]  = cpus[i];
        g_pf_orig[g_pf_n] = prior;
        g_pf_n++;
    }
}

static void dbl_restore(void)
{
    for (int i = 0; i < g_pf_n; i++)
        plat_cpu_prefetch_restore(g_pf_cpu[i], g_pf_orig[i]);
    g_pf_n = 0;
    plat_cpu_freq_restore_all();
}

static void dbl_restore_sig(int sig)
{
    dbl_restore();
    _exit(128 + sig);
}
static uint64_t         g_vic_blocks;      /* victim region, in 2 MiB blocks */

/* "4-19,36" -> cpu ids. Returns the count, or -1 on garbage. */
static int parse_cpulist(const char *s, int *out, int max)
{
    int n = 0;
    const char *p = s;

    if (!s || !*s) return 0;
    while (*p && n < max) {
        char *end;
        long a = strtol(p, &end, 10);
        long b = a;
        if (end == p) return -1;
        p = end;
        if (*p == '-') {
            p++;
            b = strtol(p, &end, 10);
            if (end == p || b < a) return -1;
            p = end;
        }
        for (long v = a; v <= b && n < max; v++) out[n++] = (int)v;
        if (*p == ',') p++;
        else if (*p) return -1;
    }
    return *p ? -1 : n;
}

static hi_group_t parse_interf_group(const char *s)
{
    int g;
    for (g = 0; g < HI_NGROUPS; g++)
        if (!strcmp(s, HI_GROUP_NAMES[g])) return (hi_group_t)g;
    return (hi_group_t)-1;
}

/* ------------------------------------------------------------------ */
/* The re-dirty pool (path1 v3, ds §3.5)                               */
/* ------------------------------------------------------------------ */
/*
 * k host cores, each owning one contiguous slice of PORT 0's active set,
 * looping stores over every line of their own slice, unpaced.
 *
 * WHY NOT bw_holder_start(BW_HOLD_DIRTY, BW_SPLIT_CONTIG).  That holder places
 * the state ONCE and then deliberately never touches the working set again --
 * its own header says a re-touch "would pull back lines the measured actor had
 * just snooped away and quietly change the state under test", which is exactly
 * right for the corner it serves.  Here the re-touch IS the mechanism.  ds
 * §3.5 sets out two existing measurements that contradict each other about
 * what a device RdCurr leaves behind on a host M copy -- the 2026-07-24
 * single-line probe says the copy SURVIVES on both sockets, the 2026-08-20
 * bandwidth 2x2 says an S0 holder's copy is written back and destroyed -- and
 * the pressure has to be correct either way:
 *
 *   copy survives   -> the loop stores into lines that are already M in this
 *                      core's L2.  Pure L2 hits, no coherence traffic, no
 *                      memory traffic: the pressure is exactly port 0's reads.
 *   copy destroyed  -> the loop RFOs each line back, so every device read
 *                      costs one writeback plus one refetch.  The pressure
 *                      then scales WITH the rate rung instead of sitting as a
 *                      fixed floor.
 *
 * A one-shot placement would be wrong in the second case and would decay down
 * the rate ladder, drawing the decay as if it were load.
 *
 * NOT paced, and it does not need to be: it is bounded by port 0's consumption
 * in the destroyed case and free in the survived case.  Teardown is the same
 * go=0-then-stop=1 rule as every other pool here (hi_interf.h invariant 2).
 */
typedef struct {
    volatile uint64_t go;
    char pad0[64 - sizeof(uint64_t)];
    volatile uint64_t stop;
    char pad1[64 - sizeof(uint64_t)];
} __attribute__((aligned(64))) dbl_rd_ctl_t;

typedef struct {
    dbl_rd_ctl_t     *ctl;
    char             *slice;
    uint64_t          bytes;
    int               cpu;
    pthread_t         thr;
    volatile int      ready;
    volatile int      pin_err;
    volatile int      parked;
    volatile uint64_t lines;
} __attribute__((aligned(64))) dbl_rd_worker_t;

static void *dbl_redirty_fn(void *argp)
{
    dbl_rd_worker_t *w = argp;
    /* 0 == pinning failed (plat_cpu.h).  An unpinned re-dirty thread floats
     * across sockets and holds the set in the wrong socket's L2, which is the
     * whole variable this row sweeps -- fatal, not cosmetic. */
    w->pin_err = (plat_cpu_pin_and_ramp(w->cpu) == 0);
    w->ready   = 1;

    uint64_t n = 0;
    for (;;) {
        if (w->ctl->stop) break;
        while (!w->ctl->go) {
            w->parked = 1;
            if (w->ctl->stop) goto out;
            _mm_pause();
        }
        w->parked = 0;
        uint64_t did = 0;
        for (uint64_t off = 0; off < w->bytes; off += HI_LINE) {
            if (!w->ctl->go || w->ctl->stop) break;
            /* Offset 0, a plain store: this arena carries no chase chain and
             * no live data -- the device only ever reads it.  The VALUE is a
             * thread-lifetime counter so successive passes differ; the LINE
             * COUNT is accumulated separately, because main zeroes w->lines
             * per cell and assigning the lifetime total would overwrite that
             * zeroing -- which is how every cell came to report the whole
             * run's store count (31.5e9) on 2026-08-20. */
            *(volatile uint64_t *)(w->slice + off) = n;
            n++;
            did++;
        }
        w->lines += did;
    }
out:
    return NULL;
}

static void dbl_redirty_park(dbl_rd_ctl_t *ctl, dbl_rd_worker_t *ws, int n)
{
    if (n <= 0) return;
    ctl->go = 0;
    for (int i = 0; i < 500; i++) {           /* <= ~5 s */
        int all = 1;
        for (int k = 0; k < n; k++) if (!ws[k].parked) { all = 0; break; }
        if (all) return;
        usleep(10000);
    }
    fprintf(stderr, "[redirty] park timeout\n");
}

static void dbl_redirty_quit(dbl_rd_ctl_t *ctl, dbl_rd_worker_t *ws, int n)
{
    if (n <= 0) return;
    ctl->go   = 0;                            /* go FIRST, then stop        */
    ctl->stop = 1;
    for (int i = 0; i < n; i++) pthread_join(ws[i].thr, NULL);
}

static uint64_t dbl_redirty_lines(const dbl_rd_worker_t *ws, int n)
{
    uint64_t s = 0;
    for (int i = 0; i < n; i++) s += ws[i].lines;
    return s;
}

static int run_cell(tgen_handle_t *h, const cfg_t *cfg,
                    uint64_t antag_pa, uint64_t antag_lines,
                    uint64_t victim_pa, uint64_t victim_lines,
                    double rate_mops, bw_imc_t *imc,
                    dbl_win_t *wins, dbl_cell_t *out)
{
    tgen_config_t c1, c0;          /* c1 = victim (port 1), c0 = antagonist */
    tgen_bstat_t  b_end;
    bw_imc_res_t  imc0, imc1;
    uint64_t      s[3], prev[3];
    double        t0, t_last;
    uint32_t      antag_times, victim_times;
    int           nwin = 0, quiet = 0, rc = 0, i, seen_antag = 0;
    uint64_t      cum_p1 = 0;      /* victim ARs so far -> the cursor        */
    uint64_t      cum_p0 = 0;      /* GDir `shared`: port 0's own cursor      */
    /* GDir `shared` (ds 2026-08-21 §2.3).  press_k is the coverage
     * denominator: port 0 strides k lines per request, so it touches exactly
     * 1/k of the lines port 1 will read, each at most once -- the at-most-once
     * rule that keeps the achieved GiB/s on the x axis honest (gate G6). */
    const int     gdir_shared = cfg->gdir && cfg->press_shared
                                && rate_mops != DBL_RATE_OFF;
    int           press_k     = 0;
    double        p0_mops     = 0.0;
    uint64_t      lead_lines  = 0;
    long long     lead_min = 0, lead_end = 0;
    /* rate_mops == 0 means UNPACED — that is what TGEN_RATE 0 means in the RTL
     * and this program does not redefine it. The zero-load anchor is a
     * separate cell, DBL_RATE_OFF, which arms no antagonist at all. */
    const int     antag_on = (rate_mops != DBL_RATE_OFF);
    double        cell_s;

    memset(out, 0, sizeof(*out));
    out->rate_mops = rate_mops;

    /* Cell length. The engine does not wrap in normal mode, so the walk cannot
     * be longer than its region — that is the hard bound, and running off the
     * end would put the device on PAs this process does not own. An unpaced
     * antagonist is sized against the measured ~400 Mops/s engine ceiling. */
    uint32_t antag_press_ops = 0;
    if (gdir_shared) {
        /* THE LADDER ENTRY IS k, NOT A RATE.  In `shared` mode the dose is
         * coverage, and coverage is set by the stride; the RATE then follows
         * from it, because holding a constant lead means port 0 must advance
         * through the address space at the same speed port 1 does:
         *
         *     p0 address rate = p0_mops x k x 64 B/s
         *     p1 address rate = probe_mops x 64 B/s        =>  p0 = probe / k
         *
         * probe_mops is the UNLOADED probe rate, taken from this row's own
         * `off` cell (main writes it back into cfg after that cell) or given
         * with --probe-mops.  Using the unloaded rate is deliberate and it is
         * the safe direction: pressure only ever SLOWS port 1, so the lead can
         * only grow, never invert.  The measured lead below proves it. */
        double probe = cfg->probe_mops > 0.0 ? cfg->probe_mops : 2.4;
        press_k = (int)(rate_mops + 0.5);
        if (press_k < 1) press_k = 1;
        p0_mops = probe / (double)press_k;
        cell_s  = cfg->duration_s;
        double want = cell_s * probe * 1e6 * 1.5;
        if (want > (double)victim_lines) want = (double)victim_lines;
        if (want < 1.0) want = 1.0;
        victim_times = (uint32_t)want;
        lead_lines = (uint64_t)cfg->press_lead_lines;
        /* Port 0 covers 90 % of port 1's walk and then stops, which is what
         * ends the cell (two quiet windows).  Sized SHORT on purpose: if port
         * 1 finished first instead, every remaining window would be an
         * unloaded victim averaged into the same number. */
        double span = (double)victim_times * 0.9 - (double)lead_lines;
        if (span < 1.0) span = 1.0;
        double ops = span / (double)press_k;
        if (ops < 1.0) ops = 1.0;
        if (ops > 4e9) ops = 4e9;
        antag_times = (uint32_t)ops;
    } else
    /* --host-hold takes the same branch as --hit and for the same reason: its
     * working set is HOST-CACHE-sized (1-24 MiB, not 1 GiB), so a once-through
     * antagonist would finish inside a single BSTAT shutter.  What differs
     * between the two flags is WHICH cache holds the set and how the cell is
     * gated, not how long the cell has to be. */
    if (cfg->l2f) {
        /* path1 v3 inverts the sizing the other way round from --hit.
         *
         * PORT 0 wraps a small active set (TGEN_MODE_PRESSURE), because the
         * set has to stay inside the re-dirty cores' L2 -- 8 MiB over 8 cores
         * is 1 MiB each -- and a once-through walk of 8 MiB finishes inside a
         * single BSTAT shutter.  Its op count therefore lives in
         * TGEN_PRESSURE_OPS and is derived from the commanded rate, so the
         * antagonist runs for about `duration_s` and then stops, which is
         * what ends the cell.
         *
         * PORT 1 still walks its own large region ONCE (SERIALIZE refuses
         * PRESSURE, and serialization is what makes throughput the reciprocal
         * of latency).  It must OUTLAST the antagonist or the tail of the
         * cell is an unloaded victim averaged into the same number, so its op
         * count is sized from a generous 2.5 Mops/s upper bound and capped by
         * the region.  ds §3.2 sizes the region for that: 2 s at the slowest
         * rung is ~320 MiB, and the region is ~1 GiB. */
        double issue_mops = (rate_mops > 0.0) ? rate_mops : 400.0;
        cell_s = cfg->duration_s;
        double want = cell_s * 2.5e6 * 1.5;
        if (want > (double)victim_lines) want = (double)victim_lines;
        if (want < 1.0) want = 1.0;
        victim_times = (uint32_t)want;
        double want_ops = issue_mops * 1e6 * cell_s;
        if (want_ops < 1.0) want_ops = 1.0;
        if (want_ops > 4e9) want_ops = 4e9;      /* 32-bit register */
        antag_times     = (uint32_t)antag_lines;   /* the ACTIVE SET */
        antag_press_ops = (uint32_t)want_ops;      /* the op count   */
    } else if (cfg->hit || cfg->host_hold_on) {
        /* --hit inverts which engine bounds the cell.
         *
         * The working set is at most 192 KiB so it fits the DCOH, which makes
         * both regions tiny: an unpaced antagonist would walk 1536 lines in a
         * few microseconds, shorter than a single BSTAT shutter. So the
         * antagonist runs in TGEN_MODE_PRESSURE, where TIMES becomes the
         * ACTIVE-SET SIZE and the engine WRAPS over it, and the op count moves
         * to TGEN_PRESSURE_OPS. Its active set is the whole antagonist region
         * and its op count is time-derived, exactly as before.
         *
         * The victim cannot do the same: PRESSURE refuses SERIALIZE (the RTL
         * refuses the launch outright), and SERIALIZE is what makes its
         * throughput the reciprocal of its latency. So the victim still walks
         * its region ONCE, and the cell is only as long as that walk --
         * ~2400 lines at a ~130 ns DCOH hit is ~320 us, which is ~26 shutters.
         * That is the v1 limitation, and it is why --hit wants a large
         * --victim-frac. Lifting it needs the victim RE-LAUNCHED per pass
         * while port 0 keeps running, which is not something this code can
         * assume works without a hardware check. */
        double issue_mops = (rate_mops > 0.0) ? rate_mops : 400.0;
        victim_times = (uint32_t)victim_lines;
        if (victim_times < 1) victim_times = 1;
        /* 400 ns/op is the pessimistic end (a miss); the cell ends when the
         * victim does, and the antagonist must not stop first. */
        cell_s = (double)victim_times * 400e-9;
        double want_ops = issue_mops * 1e6 * cell_s * 1.5;
        if (want_ops < 1.0) want_ops = 1.0;
        if (want_ops > 4e9) want_ops = 4e9;      /* 32-bit register */
        antag_times      = (uint32_t)antag_lines;   /* the ACTIVE SET */
        antag_press_ops  = (uint32_t)want_ops;      /* the op count   */
    } else {
        double issue_mops = (rate_mops > 0.0) ? rate_mops : 400.0;
        double want_ops   = issue_mops * 1e6 * cfg->duration_s;
        if (want_ops > (double)antag_lines) want_ops = (double)antag_lines;
        if (want_ops < 1.0) want_ops = 1.0;
        antag_times = (uint32_t)want_ops;
        cell_s = antag_on ? (double)antag_times / (issue_mops * 1e6)
                          : cfg->duration_s;
        /* The victim must outlast the antagonist, or the tail of the cell is
         * unloaded and silently averaged in. 2.5 Mops/s is a generous upper
         * bound on a serialized engine (400 ns/op); the region caps it. */
        double want = cell_s * 2.5e6 * 1.5;
        if (want > (double)victim_lines) want = (double)victim_lines;
        if (want < 1.0) want = 1.0;
        victim_times = (uint32_t)want;
    }

    /* Victim: serialized, unpaced (serialization is its own throttle). */
    memset(&c1, 0, sizeof(c1));
    c1.address    = victim_pa;
    c1.times      = victim_times;
    c1.stride     = 64;
    c1.cache_hint = cfg->victim_hint4;   /* port 1 may differ (ds 2026-08-21 §3) */
    c1.is_write   = cfg->victim_write;   /* E8c */
    if (cfg->victim_write) {
        c1.pattern       = DBL_WR_PATTERN;
        c1.pattern_delta = DBL_WR_PATTERN_DELTA;
    }
    c1.skip_reset = 1;
    c1.target_hdm = cfg->row->hdm;
    c1.d2h_bypass = cfg->row->d2h_bypass;
    c1.mops       = 0.0;

    /* Antagonist: open loop, rate-capped. */
    c0 = c1;
    c0.address = antag_pa;
    c0.cache_hint = cfg->hint4;          /* c1 carried the VICTIM's hint; the stream gets --hint */
    c0.is_write   = cfg->press_write;    /* E8c; c1's copy above may disagree */
    if (cfg->press_write) {
        c0.pattern       = DBL_WR_PATTERN;
        c0.pattern_delta = DBL_WR_PATTERN_DELTA;
    } else {
        c0.pattern = 0; c0.pattern_delta = 0;
    }
    c0.times   = antag_on ? antag_times : 0u;
    c0.mops    = (rate_mops > 0.0) ? rate_mops : 0.0;
    /* path1 v3: PORT 0 IS ALWAYS `nc`, whatever port 1 measures with.
     * The two hint lines of this family differ only in what the VICTIM does
     * (RdCurr vs RdShared); an allocating hint on the pressure engine would
     * also make it fill the 256 KiB DCOH, so the `c` line would be measuring
     * DCOH pressure on top of the forwarding it is supposed to isolate
     * (ds §3.5, blind spot 9). */
    if (cfg->l2f) c0.cache_hint = TGEN_HINT_RD_NC;
    if (gdir_shared) {
        /* PORT 0 ON PORT 1's OWN REGION.  Not PRESSURE mode: this is a single
         * strided pass, so every line it touches is touched once and the whole
         * span is covered evenly rather than a small active set being
         * re-walked.  The lead is an ADDRESS OFFSET, held by the rate above. */
        c0.address      = victim_pa + lead_lines * 64u;
        c0.stride       = (uint32_t)(64u * (unsigned)press_k);
        c0.times        = antag_times;
        c0.mops         = p0_mops;
        c0.pressure_ops = 0u;
    }
    /* --hit / path1 v3: TIMES above is the ACTIVE SET, and the op count lives
     * here.  Both fields are sticky config registers, so this must be written
     * on every launch, not only the first (traffic_generator.h,
     * tgen_config_t). */
    c0.pressure_ops = (cfg->hit || cfg->l2f) ? antag_press_ops : 0u;

    /* Every cell is a fresh single pass from block 0. Republish before the
     * launch, not after: an interferer left aiming at the previous cell's
     * end-of-walk cursor would spend the first windows of this cell touching
     * lines the victim will not reach for a hundred milliseconds. */
    atomic_store_explicit(&g_vic_cur_block, 0, memory_order_release);

    if (tgen_reset(h) || tgen_check_ready(h) || tgen_set_mode(h, 0)) {
        snprintf(out->why, sizeof(out->why), "could not reach idle before launch");
        return -1;
    }
    if (imc) (void)bw_imc_read(imc, &imc0);
    if (tgen_bstat_arm(h)) {
        snprintf(out->why, sizeof(out->why), "bstat arm failed");
        return -1;
    }

    /* The mode is per-leg: it rides in each CONFIG_Pn command packet
     * (traffic_generator_csr.sv:322), which is what lets port 1 serialize
     * while port 0 wraps.  PRESSURE is refused for target_hdm / d2h_bypass /
     * SERIALIZE / a write, which is why --hit is host-attached read rows
     * only. */
    /* E8c: PRESSURE MODE IS UNREACHABLE FOR A WRITE STREAM.
     * tgen_pressure_launch_bad() (traffic_generator_pkg.sv:442-461) refuses
     * cache_hint[4] outright, and the host mirror refuses it first
     * (traffic_generator.c:2590), so a write antagonist must run as a plain
     * ISSUE task.  A plain task does NOT wrap -- its addresses are
     * address + i*stride -- so its `times` is sized to the arena and one
     * launch covers the arena once; the sampling loop below already ends the
     * cell when port 0 goes quiet, which is exactly when that pass finishes.
     * The alternative the work order names, a walking ISSUE task with
     * TIMES = k*2^m, wraps but delivers only 24 Mops/s (E5-p0,
     * doc/opened_issues/cha_imc_bottleneck/README.md), 6 % of this device's
     * WOWrInvF ceiling, so it cannot reach any rung of the ladder. */
    int p0_mode = (cfg->hit || cfg->host_hold_on || cfg->l2f)
                      ? (int)TGEN_MODE_PRESSURE : 0;
    if (cfg->press_write) p0_mode = 0;
    if (tgen_dual_launch_modes(h, &c1, (int)TGEN_MODE_SERIALIZE,
                               antag_on ? &c0 : NULL, p0_mode,
                               /*timeout_ms=*/0)) {
        snprintf(out->why, sizeof(out->why), "dual launch failed");
        return -1;
    }

    /* Sampling loop. Every iteration is one shutter plus three counter reads. */
    t0 = now_ms();
    if (tgen_bstat_sample(h, dbl_win_idx, 3, prev, DBL_SAMPLE_TMO_MS)) {
        snprintf(out->why, sizeof(out->why), "first sample failed");
        rc = -1;
        goto stop;
    }
    t_last = t0;

    while (nwin < cfg->max_windows) {
        if (tgen_bstat_sample(h, dbl_win_idx, 3, s, DBL_SAMPLE_TMO_MS)) {
            snprintf(out->why, sizeof(out->why), "sample %d failed", nwin);
            rc = -1;
            goto stop;
        }
        wins[nwin].cycles = s[0] - prev[0];
        wins[nwin].p1_ar  = s[1] - prev[1];
        wins[nwin].p0_ar  = s[2] - prev[2];
        memcpy(prev, s, sizeof(prev));
        t_last = now_ms();

        /* Publish the victim's position for the host interferer. Free: the
         * AR count is already in hand. Clamped at the region end because the
         * pool's window pickers require cur <= extent_blocks. */
        cum_p1 += wins[nwin].p1_ar;
        {
            uint64_t blk = cum_p1 / HI_LINES_PER_BLOCK;
            if (blk > g_vic_blocks) blk = g_vic_blocks;
            atomic_store_explicit(&g_vic_cur_block, blk, memory_order_release);
        }
        /* THE LEAD WITNESS, free: both AR counts are already in hand, so no
         * extra MMIO round trip.  Port 0's address advances k x 64 B per
         * request and port 1's 64 B, both from their own bases, so the
         * difference is the lead in bytes.  A negative value means port 0 fell
         * behind and the cell stopped being a lead-window experiment. */
        if (gdir_shared) {
            cum_p0 += wins[nwin].p0_ar;
            long long lead = (long long)(lead_lines * 64u)
                           + (long long)cum_p0 * (long long)press_k * 64
                           - (long long)cum_p1 * 64;
            if (nwin == 0 || lead < lead_min) lead_min = lead;
            lead_end = lead;
        }

        /* The antagonist finished: its ARs stop, and everything after this is
         * an unloaded victim. Two quiet windows in a row, so one scheduling
         * hiccup inside a single 12 us window cannot end the cell — and only
         * once the antagonist has been seen firing at all, so the launch's own
         * MMIO latency cannot be mistaken for its completion. */
        if (antag_on && wins[nwin].p0_ar > 0) seen_antag = 1;
        if (antag_on && seen_antag && wins[nwin].p0_ar == 0) {
            if (++quiet >= 2) { nwin++; break; }
        } else {
            quiet = 0;
        }
        nwin++;

        if (t_last - t0 > (double)DBL_CELL_MAX_MS) break;
    }

    out->cell_ms   = t_last - t0;
    out->win_total = nwin;
    if (gdir_shared) {
        out->press_k        = press_k;
        out->press_lead_min = lead_min;
        out->press_lead_end = lead_end;
        /* Coverage is 1/k BY CONSTRUCTION -- but only for the part of the walk
         * port 0 was actually ahead of port 1.  Report 0 rather than 1/k when
         * the lead inverted, so a broken cell cannot be read as a dosed one;
         * the two lead columns say by how much. */
        out->press_cover    = (lead_min >= 0) ? 1.0 / (double)press_k : 0.0;
        out->rate_mops      = p0_mops;   /* the rate actually programmed */
    }

stop:
    /* Shutter BEFORE the stop: a stop drains in-flight requests and those
     * cycles are not load. Same ordering rule as tgen_pressure_stop(). */
    memset(&b_end, 0, sizeof(b_end));
    if (tgen_bstat_snapshot(h, &b_end, DBL_SAMPLE_TMO_MS) == 0) {
        out->rd_acc      = b_end.c[TGEN_BSTAT_RD_INFLIGHT_ACC];
        out->rd_max      = b_end.c[TGEN_BSTAT_RD_INFLIGHT_MAX];
        out->underflow   = b_end.c[TGEN_BSTAT_INFLIGHT_UNDERFLOW];
        out->p0_ar_valid = tgen_bstat_ch(&b_end, 0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID);
        out->p0_ar_stall = tgen_bstat_ch(&b_end, 0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_STALL);
        out->p1_ar_valid    = tgen_bstat_ch(&b_end, 1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID);
        out->p1_ar_stall    = tgen_bstat_ch(&b_end, 1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_STALL);
        out->p1_ar_fire_bat = tgen_bstat_ch(&b_end, 1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
        out->bat_cycles     = b_end.c[TGEN_BSTAT_BAT_CYCLES];
        /* AXI: every valid cycle is either a stall or a handshake.  Exact. */
        out->adm_identity_ok =
            (out->p1_ar_valid == out->p1_ar_stall + out->p1_ar_fire_bat);
        out->identities_ok =
            (tgen_bstat_check_identities(&b_end, out->ident_why,
                                         sizeof(out->ident_why)) == 0);
    } else {
        snprintf(out->ident_why, sizeof(out->ident_why), "final snapshot failed");
    }

    (void)tgen_cmd(h, TGEN_CMD_STOP_BOTH);
    (void)tgen_wait_batch_timeout(h, &out->br, 2000u);
    (void)tgen_set_mode(h, 0);
    if (imc && bw_imc_read(imc, &imc1) == 0)
        out->imc_cas_rd = imc1.cas_read - imc0.cas_read;

    if (rc != 0) return rc;

    /* ---- reduce ---------------------------------------------------- */
    /*
     * MERGE FIRST, THEN GATE. A raw window is one shutter pair — about 9.5 us
     * of MMIO — and at low load that already holds ~11 victim ops. Under a
     * saturating antagonist it does not: the shakedown's unpaced cell queued
     * the victim to ~18 us per op, so a raw window held ZERO victim ARs and a
     * fixed ">= 4 ARs or drop" rule threw the entire cell away. Dropping the
     * cell where the queue is largest is the worst possible failure, so
     * consecutive raw windows are accumulated until the victim has fired
     * DBL_WIN_MIN_VICTIM_AR times and THAT is the measured window.
     *
     * The cost is honest and recorded: the window gets longer exactly where
     * the latency is largest, so the tail is flattened more at high load than
     * at low. `win_merge_med` is the median number of raw windows per merged
     * one, and it is in the CSV so a reader can see how long the window was.
     */
    {
        dbl_win_t *m = malloc(sizeof(*m) * (size_t)(nwin ? nwin : 1));
        double *rate_v = malloc(sizeof(double) * (size_t)(nwin ? nwin : 1));
        uint64_t *lat_ps = malloc(sizeof(uint64_t) * (size_t)(nwin ? nwin : 1));
        uint64_t *merge_n = malloc(sizeof(uint64_t) * (size_t)(nwin ? nwin : 1));
        dbl_win_t acc;
        double med_rate = 0.0;
        int nmerged = 0, nrate = 0, nkept = 0, run = 0;

        if (!m || !rate_v || !lat_ps || !merge_n) {
            free(m); free(rate_v); free(lat_ps); free(merge_n);
            return -1;
        }

        memset(&acc, 0, sizeof(acc));
        for (i = 0; i < nwin; i++) {
            acc.cycles += wins[i].cycles;
            acc.p1_ar  += wins[i].p1_ar;
            acc.p0_ar  += wins[i].p0_ar;
            run++;
            if (acc.p1_ar >= DBL_WIN_MIN_VICTIM_AR) {
                m[nmerged]         = acc;
                merge_n[nmerged++] = (uint64_t)run;
                memset(&acc, 0, sizeof(acc));
                run = 0;
            }
        }
        /* The trailing partial accumulation is discarded, not padded: it is the
         * end of the cell, where the antagonist is draining. */
        out->drop_few_ar = run;

        for (i = 0; i < nmerged; i++)
            if (m[i].cycles > 0 && m[i].p0_ar > 0)
                rate_v[nrate++] = (double)m[i].p0_ar / (double)m[i].cycles;
        if (nrate > 0) {
            qsort(rate_v, (size_t)nrate, sizeof(double), cmp_dbl);
            med_rate = rate_v[nrate / 2];
        }

        for (i = 0; i < nmerged; i++) {
            if (antag_on && m[i].p0_ar == 0) { out->drop_no_antag++; continue; }
            if (antag_on && med_rate > 0.0 && m[i].cycles > 0) {
                double r = (double)m[i].p0_ar / (double)m[i].cycles;
                if (r < med_rate * (1.0 - DBL_WIN_STEADY_TOL) ||
                    r > med_rate * (1.0 + DBL_WIN_STEADY_TOL)) {
                    out->drop_unsteady++;
                    continue;
                }
            }
            /* ps, not ns: plat_dist_q_u64 sorts integers exactly, and ps keeps
             * three significant digits of a ~500 ns latency without a float
             * comparator of our own. */
            lat_ps[nkept]  = (uint64_t)((double)m[i].cycles /
                                        (double)m[i].p1_ar * 2500.0);
            merge_n[nkept] = merge_n[i];      /* compacts in place: nkept <= i */
            nkept++;
            out->d_cycles += m[i].cycles;
            out->d_p1_ar  += m[i].p1_ar;
            out->d_p0_ar  += m[i].p0_ar;
        }
        out->win_total = nmerged;
        out->win_kept  = nkept;
        if (nkept > 0) {
            plat_dist_t dm;
            plat_dist_u64(merge_n, (size_t)nkept, &dm);
            out->win_merge_med = dm.p50;
        }

        if (nkept > 0) {
            static const double Q[2] = { 0.50, 0.95 };
            double q[2];
            plat_dist_t d;
            plat_dist_q_u64(lat_ps, (size_t)nkept, Q, q, 2);
            plat_dist_u64(lat_ps, (size_t)nkept, &d);
            out->lat_p50  = q[0] / 1000.0;
            out->lat_p95  = q[1] / 1000.0;
            out->lat_mean = d.mean / 1000.0;
            out->lat_min  = d.min  / 1000.0;
            out->lat_max  = d.max  / 1000.0;
        }
        free(m);
        free(rate_v);
        free(lat_ps);
        free(merge_n);
    }

    if (out->d_cycles > 0) {
        double secs = (double)out->d_cycles / TGEN_PLD_CLK_HZ;
        double ops  = (double)(out->d_p0_ar + out->d_p1_ar);
        out->achieved_mops  = ops / secs / 1e6;
        out->bw_total_gb_s  = ops * 64.0 / secs / 1e9;
        out->bw_antag_gb_s  = (double)out->d_p0_ar * 64.0 / secs / 1e9;
    }
    if (out->d_p0_ar + out->d_p1_ar > 0)
        out->imc_cas_rd_per_op = (double)out->imc_cas_rd /
                                 (double)(out->d_p0_ar + out->d_p1_ar);
    /* Little's law over the WHOLE batch (both ports, arm to final shutter).
     * It is the corroborating mean, never the published y: its window includes
     * the ramp and the drain that the per-window gates throw away. */
    {
        uint64_t ar = tgen_bstat_ch(&b_end, 0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE) +
                      tgen_bstat_ch(&b_end, 1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
        if (ar > 0) out->lat_little = (double)out->rd_acc / (double)ar * 2.5;
    }
    return 0;
}

/* Media AR beats per device read, MEASURED by the calibration before any
 * traced cell runs. It is NOT 1: the media is accessed in variable-length AXI
 * bursts, so several consecutive reads can share one AR, and the ratio landed
 * at 0.29-0.50 across twelve windows on 2026-08-19. A coverage gate built on
 * "one media access per read" reads a healthy capture as ~31 % and invalidates
 * every cell, which is exactly what it did. */
static double g_ar_per_op = 1.0;

/* ------------------------------------------------------------------ */
/* The traced cell                                                     */
/* ------------------------------------------------------------------ */
/*
 * WHAT A TRACED CELL ADDS, AND WHAT IT COSTS.
 *
 * The windowed BSTAT cell answers "how long does one device read take" as a
 * single number. It cannot say WHERE that time goes, because the only clock
 * it reads is the engine's own start-to-finish counter. The device frames
 * can: TGEN self-reports issue and complete, the HDM monitor reports the
 * media AR and R, and all four ride the same 48-bit timer. So one victim op
 * decomposes into
 *
 *     t0 issue --[ DCOH + link + host coherence ]--> t1 media AR
 *     t1 AR    --[ EMIF media service           ]--> t2 media R
 *     t2 R     --[ return path                  ]--> t3 complete
 *
 * and that is the decomposition the whole exercise is for.
 *
 * THREE HARDWARE FACTS SHAPE THIS FUNCTION, and none of them is negotiable.
 *
 * (1) Draining is MMIO-bound at roughly 150-200 K beats/s (four BAR round
 *     trips per beat), while an unpaced victim alone makes 1.8 M media beats
 *     per second. So the traced victim is RATE-PACED. The pacer withholds
 *     `valid` on the issue side only (traffic_generator_engine.sv:210-235) and
 *     the serialize gate is a separate term, so pacing lengthens the gap
 *     BETWEEN ops and does not touch t0..t3. The cost lands somewhere honest
 *     instead: the BSTAT latency columns of a traced cell measure the pacing
 *     interval, not the latency, and are therefore not written.
 *
 * (2) A two-port START_BOTH is REFUSED while the trace is running
 *     (traffic_generator_axi.sv:270) because the TGEN ring cannot absorb two
 *     beat sources. A loaded traced cell therefore launches FIRST and starts
 *     the trace after, which costs the first few milliseconds of the cell and
 *     costs the TGEN frame entirely (port 0 floods it). Under load the HDM
 *     frame alone carries the measurement — and it can, because its hardware
 *     address filter drops the antagonist's beats before the ring, leaving
 *     only the victim's.
 *
 * (3) Neither ring reports drops. The HDM STATUS word has beat_valid and seq
 *     and nothing else. The coverage ratio (AR beats captured over victim ARs
 *     the device says it fired) is the ONLY drop witness there is, so it is
 *     computed here and written to the CSV on every traced cell.
 */

/* Median / quartiles of an unsorted tick array, converted to ns. */
static void ticks_quartiles(uint64_t *v, unsigned n,
                            double *p25, double *p50, double *p75)
{
    *p25 = *p50 = *p75 = 0.0;
    if (!n) return;
    static const double Q[3] = { 0.25, 0.50, 0.75 };
    double q[3];
    plat_dist_q_u64(v, (size_t)n, Q, q, 3);
    *p25 = q[0] * HDM_DRAIN_NS_PER_TICK;
    *p50 = q[1] * HDM_DRAIN_NS_PER_TICK;
    *p75 = q[2] * HDM_DRAIN_NS_PER_TICK;
}

/* Pair the TGEN issue/complete beats of a solo capture into the two legs the
 * HDM frame cannot see: issue -> media AR (coherence resolution) and media
 * R -> complete (return path). Both are per op, matched through the media
 * beats that sit between them.
 *
 * The matching only works because the traced victim is SERIALIZED: exactly
 * one op is outstanding, so the beat stream is a strict repetition of
 * issue, AR, R, complete. Any other interleaving means an assumption broke,
 * and those ops are counted out rather than paired by guesswork. */
static void tgen_legs(const trace_evt_t *ev, unsigned n,
                      uint64_t *pre, uint64_t *post, uint64_t *tot,
                      unsigned max, unsigned *npre, unsigned *npost,
                      unsigned *ntot)
{
    unsigned a = 0, b = 0, c = 0;
    uint64_t t_iss = 0, t_ar = 0, t_r = 0;
    int have_iss = 0, have_ar = 0, have_r = 0;

    for (unsigned i = 0; i < n; i++) {
        const trace_evt_t *e = &ev[i];
        if (e->source == TRC_TGEN && e->sub == 0) {        /* issue    */
            t_iss = e->ts; have_iss = 1; have_ar = have_r = 0;
        } else if (e->source == TRC_HDM && e->sub == HDM_PH_AR) {
            if (!have_iss) continue;
            t_ar = e->ts; have_ar = 1;
            if (a < max && t_ar >= t_iss) pre[a++] = t_ar - t_iss;
        } else if (e->source == TRC_HDM && e->sub == HDM_PH_R) {
            if (!have_ar) continue;
            t_r = e->ts; have_r = 1;
        } else if (e->source == TRC_TGEN && e->sub == 1) { /* complete */
            if (have_r && b < max && e->ts >= t_r) post[b++] = e->ts - t_r;
            if (have_iss && c < max && e->ts >= t_iss) tot[c++] = e->ts - t_iss;
            have_iss = have_ar = have_r = 0;
        }
    }
    *npre = a; *npost = b; *ntot = c;
}

/* One traced cell. `delta_lines` is the PA -> HDM device-offset mapping the
 * caller discovered; `rate_mops` follows the same convention as run_cell
 * (DBL_RATE_OFF = no antagonist, 0 = unpaced antagonist). */
static int run_traced_cell(tgen_handle_t *h, const cfg_t *cfg, hdm_drain_t *dr,
                           uint64_t antag_pa, uint64_t antag_lines,
                           uint64_t victim_pa, uint64_t victim_lines,
                           long long delta_lines, double rate_mops,
                           dbl_cell_t *out)
{
    tgen_config_t c1, c0;
    tgen_bstat_t  b_end;
    const int     antag_on = (rate_mops != DBL_RATE_OFF);
    uint32_t      antag_times, victim_times;
    int           rc = 0;

    memset(out, 0, sizeof(*out));
    out->traced         = 1;
    out->trace_vic_mops = cfg->trace_vic_mops;

    /* Sizing. The victim is paced, so its op count is the pace times the
     * cell length; the antagonist is sized exactly as in run_cell. */
    /* THE WINDOW. Default (0) is one forward walk sized to outlast the cell.
     * With --trace-window-lines the victim instead sweeps a BOUNDED window
     * over and over, which is the only way to put the device cache under
     * pressure: the DCOH holds 4096 lines (256 KiB), so a window of 8192 is
     * twice capacity and a cyclic sweep evicts every line before it comes back
     * round -- the eviction regime that costs 672 ns/op against 133 when the
     * window fits (doc/opened_issues/dcoh_allocation_rate_and_eviction.md §7).
     * A forward walk cannot reach that regime: it never revisits a line, so it
     * only ever pays compulsory misses. */
    const uint32_t win = (uint32_t)cfg->trace_window_lines;
    if (win) {
        if ((uint64_t)win > victim_lines) {
            snprintf(out->why, sizeof(out->why),
                     "window %u lines exceeds the victim region", win);
            return -1;
        }
        victim_times = win;
    } else {
        double want = cfg->trace_vic_mops * 1e6 * cfg->trace_secs * 1.5;
        if (want > (double)victim_lines) want = (double)victim_lines;
        if (want < 1.0) want = 1.0;
        victim_times = (uint32_t)want;
    }
    {
        double issue_mops = (rate_mops > 0.0) ? rate_mops : 400.0;
        double want_ops   = issue_mops * 1e6 * cfg->trace_secs;
        if (want_ops > (double)antag_lines) want_ops = (double)antag_lines;
        if (want_ops < 1.0) want_ops = 1.0;
        antag_times = (uint32_t)want_ops;

        /* THE LOAD HAS A LIFETIME, AND IT IS SHORTER THAN YOU THINK.
         *
         * The antagonist walks its region ONCE and stops -- it cannot wrap
         * (pressure_wrap refuses a target_hdm request, cache_hint[6] in
         * tgen_pressure_launch_bad) and it cannot be relaunched mid-trace
         * (that needs a two-port START_BOTH, refused while the trace runs).
         * So an unpaced antagonist over a 12.58 M-line region is done in
         * ~47 ms, and a traced cell longer than that spends the rest of its
         * life measuring an IDLE device while calling itself loaded.
         *
         * Measured 2026-08-19: a 2 s "loaded" traced cell reported pre 325 /
         * total 570 -- the solo numbers, to the nanosecond -- because 97.7 %
         * of it had no antagonist. It returned valid=1. Refuse instead. */
        if (antag_on) {
            double load_s = (double)antag_times / (issue_mops * 1e6);
            if (cfg->trace_secs > load_s * 1.05) {
                snprintf(out->why, sizeof(out->why),
                         "--trace-secs %.3f exceeds the antagonist's life "
                         "%.3f s (%u ops at %.0f Mops/s over %llu lines): the "
                         "cell would measure an IDLE device for %.0f%% of its "
                         "length. Shorten --trace-secs or enlarge --ws-bytes.",
                         cfg->trace_secs, load_s, antag_times, issue_mops,
                         (unsigned long long)antag_lines,
                         100.0 * (1.0 - load_s / cfg->trace_secs));
                out->valid = 0;
                return -1;
            }
        }
    }

    memset(&c1, 0, sizeof(c1));
    c1.address    = victim_pa;
    c1.times      = victim_times;
    c1.stride     = 64;
    c1.cache_hint = cfg->hint4;
    c1.is_write   = 0;
    c1.skip_reset = 1;
    c1.target_hdm = cfg->row->hdm;
    c1.d2h_bypass = cfg->row->d2h_bypass;
    c1.mops       = cfg->trace_vic_mops;
    c0 = c1;
    c0.address = antag_pa;
    c0.times   = antag_on ? antag_times : 0u;
    c0.mops    = (rate_mops > 0.0) ? rate_mops : 0.0;

    /* The filter window is the victim's walk, in device-offset line space.
     * Sized to the walk and not to the whole victim region: a narrower window
     * is strictly better, since every line outside it is one more chance for
     * an antagonist beat to reach a ring that has no drop counter. */
    if (hdm_drain_run_stop(dr) != 0 ||
        hdm_drain_filter(dr, (uint64_t)((long long)(victim_pa >> 6) + delta_lines) << 6,
                         victim_times) != 0) {
        snprintf(out->why, sizeof(out->why), "hdm filter programming failed");
        return -1;
    }

    if (tgen_reset(h) || tgen_check_ready(h) || tgen_set_mode(h, 0)) {
        snprintf(out->why, sizeof(out->why), "could not reach idle before launch");
        return -1;
    }
    if (tgen_bstat_arm(h)) {
        snprintf(out->why, sizeof(out->why), "bstat arm failed");
        return -1;
    }

    /* THE ORDER. Solo runs one engine, so the trace may start first and the
     * TGEN frame is usable — that cell is the only place the issue/complete
     * legs exist. Loaded runs two, so the trace MUST start after the launch
     * or the launch is refused, and the TGEN frame is left off because port 0
     * would flood it and steal drain bandwidth from the HDM frame. */
    hdm_drain_tgen_enable(dr, !antag_on || cfg->trace_tgen_load);

    if (!antag_on) {
        if (hdm_drain_run_start(dr) != 0) {
            snprintf(out->why, sizeof(out->why), "trace start failed");
            return -1;
        }
        hdm_drain_capture_arm(dr);
        if (tgen_dual_launch_modes(h, &c1, (int)TGEN_MODE_SERIALIZE,
                                   NULL, 0, /*timeout_ms=*/0)) {
            snprintf(out->why, sizeof(out->why), "solo traced launch failed");
            rc = -1;
            goto stop;
        }
        if (win) {
            /* Sweep the window until the cell is up, RE-LAUNCHING the engine
             * each time it finishes its pass.  A single-port launch under a
             * running trace is explicitly allowed (only START_BOTH is refused,
             * traffic_generator_axi.sv:270), so the trace and its timer run
             * unbroken across the sweeps and the beats of every pass land in
             * one capture.  The engine has no wrap mode available here:
             * pressure_wrap is refused in combination with SERIALIZE
             * (tgen_pressure_launch_bad), so relaunching IS the wrap. */
            double t0 = now_ms();
            while ((now_ms() - t0) < cfg->trace_secs * 1e3) {
                tgen_batch_result_t br;
                if (tgen_wait_batch_timeout(h, &br, 5000u) != 0) break;
                out->sweeps++;
                out->sweep_ops += br.p1.req_counter;
                if ((now_ms() - t0) >= cfg->trace_secs * 1e3) break;
                if (tgen_reset(h) || tgen_check_ready(h) ||
                    tgen_set_mode(h, 0) ||
                    tgen_dual_launch_modes(h, &c1, (int)TGEN_MODE_SERIALIZE,
                                           NULL, 0, 0)) {
                    snprintf(out->why, sizeof(out->why),
                             "sweep relaunch %u failed", out->sweeps);
                    rc = -1;
                    break;
                }
            }
        }
    } else {
        if (tgen_dual_launch_modes(h, &c1, (int)TGEN_MODE_SERIALIZE,
                                   &c0, 0, /*timeout_ms=*/0)) {
            snprintf(out->why, sizeof(out->why),
                     "loaded traced launch failed (TASK_REFUSED here means the "
                     "trace was already running — launch must come first)");
            return -1;
        }
        if (hdm_drain_run_start(dr) != 0) {
            snprintf(out->why, sizeof(out->why), "trace start failed");
            rc = -1;
            goto stop;
        }
        hdm_drain_capture_arm(dr);
    }

    /* No BSTAT sampling loop here, on purpose: the shutter costs ~12 us of
     * MMIO per window on the same BAR the drain thread is emptying, and ring
     * depth spent on the sampler is beats lost. The trace IS the measurement;
     * BSTAT is read once at the end for the coverage denominator. */
    if (!win) {
        struct timespec ts;
        ts.tv_sec  = (time_t)cfg->trace_secs;
        ts.tv_nsec = (long)((cfg->trace_secs - (double)ts.tv_sec) * 1e9);
        nanosleep(&ts, NULL);
    }

stop:
    hdm_drain_capture_disarm(dr);
    (void)hdm_drain_run_stop(dr);

    memset(&b_end, 0, sizeof(b_end));
    if (tgen_bstat_snapshot(h, &b_end, DBL_SAMPLE_TMO_MS) == 0) {
        out->d_p1_ar = tgen_bstat_ch(&b_end, 1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
        out->d_p0_ar = tgen_bstat_ch(&b_end, 0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
        out->d_cycles = b_end.c[TGEN_BSTAT_BAT_CYCLES];
        out->p0_ar_valid = tgen_bstat_ch(&b_end, 0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID);
        out->p0_ar_stall = tgen_bstat_ch(&b_end, 0, TGEN_BSTAT_CH_AR, TGEN_BSTAT_STALL);
        out->p1_ar_valid    = tgen_bstat_ch(&b_end, 1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_VALID);
        out->p1_ar_stall    = tgen_bstat_ch(&b_end, 1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_STALL);
        out->p1_ar_fire_bat = tgen_bstat_ch(&b_end, 1, TGEN_BSTAT_CH_AR, TGEN_BSTAT_FIRE);
        out->bat_cycles     = b_end.c[TGEN_BSTAT_BAT_CYCLES];
        /* AXI: every valid cycle is either a stall or a handshake.  Exact. */
        out->adm_identity_ok =
            (out->p1_ar_valid == out->p1_ar_stall + out->p1_ar_fire_bat);
        out->rd_acc = b_end.c[TGEN_BSTAT_RD_INFLIGHT_ACC];
        out->identities_ok =
            (tgen_bstat_check_identities(&b_end, out->ident_why,
                                         sizeof(out->ident_why)) == 0);
    } else {
        snprintf(out->ident_why, sizeof(out->ident_why), "final snapshot failed");
    }
    (void)tgen_cmd(h, TGEN_CMD_STOP_BOTH);
    (void)tgen_wait_batch_timeout(h, &out->br, 2000u);
    (void)tgen_set_mode(h, 0);
    (void)hdm_drain_filter(dr, 0, 0);
    hdm_drain_tgen_enable(dr, 0);

    if (out->d_cycles > 0) {
        double secs = (double)out->d_cycles / TGEN_PLD_CLK_HZ;
        double ops  = (double)(out->d_p0_ar + out->d_p1_ar);
        out->cell_ms       = secs * 1e3;
        out->achieved_mops = ops / secs / 1e6;
        out->bw_total_gb_s = ops * 64.0 / secs / 1e9;
        out->bw_antag_gb_s = (double)out->d_p0_ar * 64.0 / secs / 1e9;
    }

    /* ---- reduce the capture ---------------------------------------- */
    {
        hdm_drain_counts_t hc;
        const trace_evt_t *cap = hdm_drain_capture_buf(dr);
        unsigned n = hdm_drain_capture_n(dr);
        trace_evt_t *ev = NULL;

        /* SORT INTO CAUSAL ORDER FIRST. The capture buffer is in DRAIN order,
         * and the drain alternates fixed batches between the two frames, so a
         * solo cell's buffer reads as 32 media beats, then 32 TGEN beats, then
         * 32 media beats... The per-op legs are defined by the causal chain
         * issue -> media AR -> media R -> complete, and walking drain order
         * finds that chain essentially never: it is why pre/post came back 0
         * on the first run that captured both frames. trace_evt_cmp orders by
         * (ts, source, seq), which is what the shared 48-bit timer is for. */
        if (n) {
            ev = malloc(sizeof(*ev) * n);
            if (ev) {
                memcpy(ev, cap, sizeof(*ev) * n);
                qsort(ev, n, sizeof(*ev), trace_evt_cmp);
            } else {
                ev = (trace_evt_t *)cap;   /* degrade rather than lose the cell */
                n = 0;
            }
        }
        hdm_drain_counts(dr, &hc);
        out->cap_lost = hc.cap_lost;

        unsigned ar = 0, r = 0, aw = 0, b = 0, iss = 0, done = 0;
        for (unsigned i = 0; i < n; i++) {
            if (ev[i].source == TRC_HDM) {
                switch (ev[i].sub) {
                case HDM_PH_AR: ar++; break;
                case HDM_PH_R:  r++;  break;
                case HDM_PH_AW: aw++; break;
                case HDM_PH_B:  b++;  break;
                default: break;
                }
            } else if (ev[i].source == TRC_TGEN) {
                if (ev[i].sub) done++; else iss++;
            }
        }
        out->hdm_ar = ar; out->hdm_r = r; out->hdm_aw = aw; out->hdm_b = b;
        out->tgen_iss = iss; out->tgen_done = done;
        /* THE DROP WITNESS. Below 1.0 means either the ring dropped beats or
         * the device cache served the read without touching media. Neither is
         * separable from this column alone, which is exactly why it must be
         * published rather than folded into a verdict. */
        /* Expected media beats = ops / stride, because `stride` device reads
         * share one media access (measured at calibration). Dividing by the op
         * count alone would report a healthy 128 B-granule capture as 50 %
         * coverage and invalidate every cell. */
        /* THE DENOMINATOR IS THE PORT'S OWN REQUEST COUNTER, not the BSTAT
         * shutter. A traced cell reads 0 from tgen_bstat_snapshot() -- the
         * shutter is armed before the launch but the global trace RESET lands
         * between them -- so d_p1_ar is empty here and dividing by it silently
         * produced cov=0 on every traced cell. br.p1.req_counter comes back
         * with the batch and counts what port 1 actually issued. */
        /* Across a swept cell the ops are the sum over every relaunch, not the
         * last batch's counter. */
        uint64_t ops = out->sweep_ops ? out->sweep_ops
                     : out->br.p1.req_counter ? out->br.p1.req_counter
                                              : out->d_p1_ar;
        if (ops && g_ar_per_op > 0.0)
            out->hdm_cov = (double)ar / ((double)ops * g_ar_per_op);

        if (n) {
            uint64_t *v = malloc(sizeof(uint64_t) * n);
            if (v) {
                unsigned nm = hdm_pair_ar_r(ev, n, v, n, &out->media_unmatched);
                out->media_n = nm;
                ticks_quartiles(v, nm, &out->media_p25, &out->media_p50,
                                &out->media_p75);
                free(v);
            }
        }
        if (n && iss) {
            uint64_t *pre = malloc(sizeof(uint64_t) * n);
            uint64_t *post = malloc(sizeof(uint64_t) * n);
            uint64_t *tot = malloc(sizeof(uint64_t) * n);
            if (pre && post && tot) {
                unsigned na, nb, nc;
                double lo, hi2;
                tgen_legs(ev, n, pre, post, tot, n, &na, &nb, &nc);
                ticks_quartiles(pre,  na, &lo, &out->pre_p50,   &hi2);
                ticks_quartiles(post, nb, &lo, &out->post_p50,  &hi2);
                ticks_quartiles(tot,  nc, &lo, &out->total_p50, &hi2);
            }
            free(pre); free(post); free(tot);
        }
        if (ev && ev != cap) free(ev);
    }

    /* A traced cell is judged on the trace, not on the window gates that
     * never ran. The BSTAT latency columns stay zero and the reader is told
     * why by `traced`. */
    out->valid = 1;
    if (rc != 0 || out->why[0]) {
        /* A launch or a trace-start already said what went wrong. The gates
         * below would otherwise overwrite it with a downstream symptom -- "no
         * media beats captured" is true of a cell that never launched, and
         * useless for finding out why. */
        out->valid = 0;
        return rc;
    }
    if (hdm_drain_err(dr)) {
        out->valid = 0;
        snprintf(out->why, sizeof(out->why), "hdm drain MMIO error");
    } else if (out->hdm_ar == 0) {
        out->valid = 0;
        snprintf(out->why, sizeof(out->why),
                 "no media beats captured (filter window wrong, or every read "
                 "hit the device cache)");
    } else if (out->cap_lost) {
        out->valid = 0;
        snprintf(out->why, sizeof(out->why),
                 "capture buffer full: %llu beats lost — raise --trace-cap or "
                 "shorten --trace-secs", (unsigned long long)out->cap_lost);
    } else if (out->hdm_cov < 0.80 || out->hdm_cov > 1.25) {
        /* The band is two-sided and wider than the old 0.90 floor, because the
         * expected AR count is a MEASURED ratio over variable-length bursts,
         * not a constant. Too low means the ring dropped; too high means the
         * calibration ratio does not describe this cell's burst mix. */
        out->valid = 0;
        snprintf(out->why, sizeof(out->why),
                 "media AR coverage %.3f outside [0.80, 1.25] vs the "
                 "calibrated %.3f AR/op — burst mix changed or the ring "
                 "dropped", out->hdm_cov, g_ar_per_op);
    }
    return 0;
}

/* WHY THIS EXISTS. The calibration is a precondition for every traced cell,
 * it is the one step that can fail on its own, and its first hardware run
 * failed (304 AR beats for a 512-line walk) having written NO artifact at all.
 * A count alone cannot separate the three causes, and they need opposite fixes:
 *
 *   contiguous prefix, then nothing -> the WALK was cut short (the engine
 *                                      stopped early, or we stopped it)
 *   scattered gaps                  -> the RING dropped beats: pace slower
 *   a regular stride                -> not one media access per line, so the
 *                                      premise of the whole trace is wrong
 *
 * NO SORT. The engine walks ascending and the ring is FIFO, so the ARs are
 * already in walk order; scanning them in CAPTURE order costs nothing and
 * additionally catches non-monotonic arrival, which a sort would hide.
 *
 * The device timestamps decide a fourth question: the capture's ts span over
 * the op count is the ACHIEVED pace, which is how we find out whether the rate
 * cap was applied at all. */
static double g_calib_mops;   /* commanded pace of the attempt being diagnosed */

static void calib_diagnose(const trace_evt_t *ev, unsigned n, uint32_t walk)
{
    unsigned nar = 0, nr = 0, ntg = 0;
    unsigned gaps = 0, back = 0, dup = 0, lead = 0;
    uint64_t lo = 0, hi = 0, prev = 0, maxgap = 0;
    uint64_t ts_lo = UINT64_MAX, ts_hi = 0;
    int first = 1, leading = 1;

    for (unsigned i = 0; i < n; i++) {
        if (ev[i].ts < ts_lo) ts_lo = ev[i].ts;
        if (ev[i].ts > ts_hi) ts_hi = ev[i].ts;
        if (ev[i].source == TRC_TGEN) { ntg++; continue; }
        if (ev[i].source != TRC_HDM)  continue;
        if (ev[i].sub == HDM_PH_R) { nr++; continue; }
        if (ev[i].sub != HDM_PH_AR) continue;

        uint64_t a = ev[i].addr;
        if (first) { lo = hi = prev = a; first = 0; nar = 1; lead = 1; continue; }
        if (a < lo) lo = a;
        if (a > hi) hi = a;
        if (a == prev)      { dup++; leading = 0; }
        else if (a < prev)  { back++; leading = 0; }
        else if (a - prev > 1) {
            gaps++;
            if (a - prev - 1 > maxgap) maxgap = a - prev - 1;
            leading = 0;
        } else if (leading) lead++;
        prev = a;
        nar++;
    }

    printf("[calib]   beats: %u AR, %u R, %u tgen, %u captured total\n",
           nar, nr, ntg, n);
    if (nar == 0) return;
    printf("[calib]   addrs: [%llu, %llu], span %llu lines, walk was %u\n",
           (unsigned long long)lo, (unsigned long long)hi,
           (unsigned long long)(hi - lo + 1), walk);
    printf("[calib]   %u gap(s) (largest %llu lines), %u backward, %u repeat, "
           "leading contiguous run %u\n", gaps, (unsigned long long)maxgap,
           back, dup, lead);
    if (ts_hi > ts_lo) {
        double us = (double)(ts_hi - ts_lo) * HDM_DRAIN_NS_PER_TICK / 1e3;
        printf("[calib]   device-time span %.1f us -> %.4f Mops/s achieved "
               "(commanded %.4f)\n", us, (double)nar / us, g_calib_mops);
    }
    if (gaps == 0 && back == 0 && nar < walk)
        printf("[calib]   VERDICT: contiguous prefix -- the WALK was cut "
               "short, not the capture.\n");
    else if (gaps > 0)
        printf("[calib]   VERDICT: scattered gaps -- the RING dropped beats; "
               "pace slower.\n");
}

/* Run one calibration walk and report what the monitor saw.
 *
 * @delta is the CANDIDATE PA->device-offset mapping, in lines. When @filtered
 * the hardware window is programmed at that candidate, so a correct candidate
 * yields exactly the walk and nothing else; when not, everything on the bus
 * comes through and the counts are a survey of the ambient load. */
static int calib_walk(tgen_handle_t *h, const cfg_t *cfg, hdm_drain_t *dr,
                      uint64_t calib_pa, uint32_t walk, long long delta,
                      int filtered, unsigned *out_ar, unsigned *out_span,
                      unsigned *out_other)
{
    tgen_config_t c1;
    *out_ar = *out_span = *out_other = 0;

    if (hdm_drain_run_stop(dr) != 0) return -1;
    if (filtered) {
        uint64_t win = (uint64_t)((long long)(calib_pa >> 6) + delta) << 6;
        if (hdm_drain_filter(dr, win, walk) != 0) return -1;
    } else if (hdm_drain_filter(dr, 0, 0) != 0) {
        return -1;
    }
    if (tgen_reset(h) || tgen_check_ready(h) || tgen_set_mode(h, 0)) return -1;

    memset(&c1, 0, sizeof(c1));
    c1.address    = calib_pa;
    c1.times      = walk;
    c1.stride     = 64;
    c1.cache_hint = cfg->hint4;
    c1.skip_reset = 1;
    c1.target_hdm = cfg->row->hdm;
    c1.d2h_bypass = cfg->row->d2h_bypass;
    c1.mops       = cfg->trace_vic_mops;

    hdm_drain_tgen_enable(dr, 0);
    if (hdm_drain_run_start(dr) != 0) return -1;
    hdm_drain_capture_arm(dr);

    if (tgen_dual_launch_modes(h, &c1, (int)TGEN_MODE_SERIALIZE,
                               NULL, 0, /*timeout_ms=*/0) != 0) {
        hdm_drain_capture_disarm(dr);
        (void)hdm_drain_run_stop(dr);
        return -1;
    }
    {
        double us = (double)walk / (cfg->trace_vic_mops * 1e6) * 1e6 * 2.0
                  + 200000.0;
        struct timespec ts;
        ts.tv_sec  = (time_t)(us / 1e6);
        ts.tv_nsec = (long)((us - (double)ts.tv_sec * 1e6) * 1e3);
        nanosleep(&ts, NULL);
    }
    hdm_drain_capture_disarm(dr);
    (void)hdm_drain_run_stop(dr);
    {
        tgen_batch_result_t br;
        (void)tgen_cmd(h, TGEN_CMD_STOP_BOTH);
        (void)tgen_wait_batch_timeout(h, &br, 2000u);
        (void)tgen_set_mode(h, 0);
    }

    const trace_evt_t *ev = hdm_drain_capture_buf(dr);
    unsigned n = hdm_drain_capture_n(dr);
    uint64_t lo = UINT64_MAX, hi = 0;
    for (unsigned i = 0; i < n; i++) {
        if (ev[i].source != TRC_HDM) continue;
        if (ev[i].sub == HDM_PH_AR) {
            (*out_ar)++;
            if (ev[i].addr < lo) lo = ev[i].addr;
            if (ev[i].addr > hi) hi = ev[i].addr;
        } else if (ev[i].sub != HDM_PH_R) {
            (*out_other)++;            /* AW/B: writes, never ours */
        }
    }
    if (*out_ar) *out_span = (unsigned)(hi - lo + 1);
    return 0;
}

/* Discover the PA -> HDM device-offset mapping.
 *
 * THE FILTER IS THE DISCRIMINATOR, AND THAT IS THE WHOLE DESIGN. Two earlier
 * versions of this failed on hardware for the same underlying reason -- both
 * tried to recognise the walk by the SHAPE of the captured addresses, and the
 * shape is not ours to predict:
 *
 *   v1 required one AR per line walked, with the filter OFF. But the HDM node
 *   is an ordinary NUMA node holding live host allocations, so ambient host
 *   traffic crosses the same EMIF: one 512-line walk saw 268 AR / 102 R /
 *   3282 AW / 1974 B over 268M lines, mostly foreign writes.
 *
 *   v2 required a uniform stride, having measured a clean 256 AR at stride 2
 *   once. That was luck. The media is accessed in VARIABLE-LENGTH AXI bursts:
 *   twelve consecutive fresh windows returned 151-182 ARs each, with address
 *   differences of 2, 4, 6 and 8 lines. One AR covers a burst, the monitor
 *   does not record arlen, and so the AR count per line walked is simply not
 *   a constant of this platform.
 *
 * What IS reliable: with the window programmed, a CORRECT candidate admits
 * beats from our walk and a WRONG one admits nothing at all, because every
 * other address is dropped in hardware before the ring. So the test is just
 * "did our window produce traffic, and did all of it land inside the window" --
 * no assumption about burst size, granule, or caching. The ambient flood, the
 * device cache and the burst length all stop mattering.
 *
 * The AR-per-op ratio is MEASURED here rather than assumed, and handed to the
 * traced cells: a coverage ratio built on "one media access per read" would
 * read a healthy capture as 31 % and invalidate every cell.
 */
static int calibrate_offset(tgen_handle_t *h, const cfg_t *cfg, hdm_drain_t *dr,
                            uint64_t victim_pa, uint64_t victim_lines,
                            long long *delta_lines)
{
    const uint32_t WALK = 512;
    /* A wrong candidate yields ZERO, so the bar only has to separate "real
     * traffic" from "nothing". Well below the 151 seen at the worst window. */
    const unsigned MIN_AR = 32;
    unsigned nar = 0, span = 0, other = 0;

    if (victim_lines < (uint64_t)WALK * 4) {
        fprintf(stderr, "[calib] victim region is %llu lines, too small\n",
                (unsigned long long)victim_lines);
        return -1;
    }
    g_calib_mops = cfg->trace_vic_mops;

    /* The MIDDLE of the region: hdm_smoke() reads victim_pa itself with this
     * same allocating hint and every traced cell walks forward from it, so the
     * head is the one part guaranteed to be dirty. The mapping is affine, so a
     * delta proven anywhere holds everywhere. */
    uint64_t calib_pa   = victim_pa + (victim_lines / 2) * 64u;
    uint64_t calib_line = calib_pa >> 6;

    if (calib_walk(h, cfg, dr, calib_pa, WALK, 0, /*filtered=*/1,
                   &nar, &span, &other) != 0) {
        fprintf(stderr, "[calib] candidate walk failed to run\n");
        return -1;
    }

    /* Every captured AR must lie inside the window we asked for. The filter
     * should guarantee it; checking says so rather than trusting it, and it is
     * the one thing that would betray a delta that is wrong but not so wrong
     * that the window missed the walk entirely. */
    int inside = 1;
    {
        const trace_evt_t *ev = hdm_drain_capture_buf(dr);
        unsigned n = hdm_drain_capture_n(dr);
        for (unsigned i = 0; i < n; i++) {
            if (ev[i].source != TRC_HDM || ev[i].sub != HDM_PH_AR) continue;
            if (ev[i].addr < calib_line || ev[i].addr >= calib_line + WALK) {
                inside = 0;
                break;
            }
        }
    }

    /* A few foreign beats are tolerated. `other` counts AW/B inside our own
     * window -- a write to the victim's pages, which the allocator's own
     * fault-in can produce -- and demanding exactly zero rejected an otherwise
     * perfect calibration (168 AR, all inside, 1 stray write) on the first try.
     * The discrimination is the AR count and containment; a WRONG delta yields
     * no ARs at all, and no number of stray writes can fake one. */
    if (nar >= MIN_AR && inside && other <= nar / 16 + 4) {
        *delta_lines = 0;
        g_ar_per_op  = (double)nar / (double)WALK;
        printf("[calib] delta = 0 lines (device offset == PA), verified: the "
               "window at PA 0x%016" PRIx64 " admitted %u AR, all inside it, "
               "and %u foreign beats.\n", calib_pa, nar, other);
        printf("[calib] media AR per device read = %.3f (%u AR for %u reads, "
               "span %u lines). Bursts are VARIABLE, so this is a measured "
               "ratio for the coverage gate, not a fixed granule.\n",
               g_ar_per_op, nar, WALK, span);
        return 0;
    }

    fprintf(stderr,
        "[calib] candidate delta=0 REJECTED: %u AR (need >=%u), all-inside=%d, "
        "%u foreign beats (allow <=%u).\n",
        nar, MIN_AR, inside, other, nar / 16 + 4);
    printf("[calib] windowed attempt:\n");
    calib_diagnose(hdm_drain_capture_buf(dr), hdm_drain_capture_n(dr), WALK);
    (void)hdm_drain_filter(dr, 0, 0);
    return -1;
}

static void judge_cell(const cfg_t *cfg, dbl_cell_t *c)
{
    c->valid = 1;
    c->why[0] = '\0';

#define BAD(...) do { c->valid = 0; snprintf(c->why, sizeof(c->why), __VA_ARGS__); return; } while (0)

    if (c->underflow)        BAD("inflight_underflow set");
    if (!c->identities_ok)   BAD("identities: %s", c->ident_why);
    if (c->br.p1.cycles_ovfl || c->br.p0.cycles_ovfl) BAD("cycles_ovfl");
    if (c->br.agg != TGEN_STATUS_SUCCESS && c->br.agg != TGEN_STATUS_STOPPED)
        BAD("agg status %s", tgen_status_str(c->br.agg));
    if (c->win_total <= 0)   BAD("no windows");
    if (c->win_kept * 100 < c->win_total * 60)
        BAD("only %d/%d windows kept (<60%%)", c->win_kept, c->win_total);
    /* Host-attached rows only: the device must be reaching DRAM, not the host
     * LLC. HDM media is behind the FPGA EMIF and never shows up in iMC CAS.
     *
     * THE COUNTER IS SOCKET-WIDE, so this is only a discriminator once the
     * device's own stream dominates it. The shakedown's zero-load cell issued
     * 57 k ops in 38 ms and read 1.569 CAS/op — that excess is the box's
     * ambient traffic, not a device miss, and gating on it would throw away
     * every low-rate cell including the anchor the whole curve is read
     * against. Below the floor the ratio is still recorded; it just does not
     * decide anything. */
    /* ...and a HOST INTERFERER destroys the discriminator outright. The
     * counter is socket-wide but the denominator counts only DEVICE ops, so a
     * 2 GiB/s host pool adds ~33 M CAS/s to a cell whose device stream is a
     * few M ops -- cas/op lands near 7 and EVERY loaded cell would be judged
     * invalid, silently, with analyze.py then dropping them. The ratio is
     * still recorded; it simply cannot decide anything once a second agent is
     * on the same memory controller. */
    if (cfg->hit) {
        /* The warm pass ran on a just-flushed buffer, so it is a known miss.
         * If the measured pass is not meaningfully faster, the working set is
         * not staying in the DCOH and the cell is measuring a miss under
         * another name.  See the DBL_HIT_RATIO_MAX block for why cas/op
         * cannot be used here. */
        if (c->warm_lat_p50 <= 0.0)
            BAD("no warm pass to compare against");
        if (c->lat_p50 > c->warm_lat_p50 * DBL_HIT_RATIO_MAX)
            BAD("measured %.0f ns vs warm(miss) %.0f ns = %.2f, above %.2f — "
                "the working set is not staying in the DCOH",
                c->lat_p50, c->warm_lat_p50,
                c->lat_p50 / c->warm_lat_p50, DBL_HIT_RATIO_MAX);
    } else if (cfg->host_hold_on) {
        /* NO iMC GATE AT ALL UNDER --host-hold, and the reason is the same one
         * that disables it under an interferer: the counter is SOCKET-WIDE and
         * this mode puts a second, large memory actor on that socket.
         *
         * The placement is re-established before every cell -- 32 cores
         * dirtying a 24 MiB window, plus the per-rep clflush sweep and the
         * writebacks both of those produce -- and all of it lands on the same
         * memory controller the device is being measured against.  That
         * traffic swamps a denominator that counts only DEVICE ops.
         *
         * This was tried the other way first and the numbers say why it does
         * not work.  An INVERTED gate (cas/op must be LOW, threshold 0.35) was
         * in place on 2026-08-20 and it rejected the L2 and LLC cells at
         * cas/op 2.25 and 2.46 -- while path2's genuine COLD-DRAM cells on the
         * same row read 1.02 loaded and 3.90 solo
         * (doc/writing/plots/path2_bw_lat_curve/data_interf2g/none/
         * summary_d__s0dram.csv).  A "failing" host-cache cell therefore read
         * LOWER than a passing DRAM one: the counter does not separate the two
         * cases here at all, in either direction.
         *
         * What replaces it is a CONTROL, not a counter: the same cell shape
         * run with --host-hold cold, where the device provably reaches memory.
         * The 2026-08-20 smoke measured 433 ns core-held and 460 ns LLC-held
         * against 949.8 ns for path2's cold row, and that gap is the evidence
         * the host cache is the source.  run_path1_dev_levels.sh runs the cold
         * arm at every level for exactly this reason.
         *
         * imc_cas_rd_per_op is still recorded on every cell. It is a
         * diagnostic here, never a verdict. */
        (void)0;
    } else if (cfg->l2f) {
        /* ds §5 G2's device form.  The probe cannot check "was block c swept
         * before I entered it" here -- the device publishes its cursor at
         * ~2 MiB granularity from the host's sampling loop, not per line --
         * so the available signal is the sweeper's own side of it: a block it
         * reached only after the victim had already passed. */
        if (c->hold_over > 0)
            BAD("holder pool overran %llu block(s) -- the victim reached them "
                "before the sweep did, so those lines were not held",
                (unsigned long long)c->hold_over);
        /* ds §5 G6, CORRECTED 2026-08-20 AND MEASURED FIRST -- the spec's
         * form cannot work on these rows and the reason is arithmetic.
         *
         * ds §5 asks for `imc_cas_rd / device_op < 0.35`, with 0.09-0.16 for a
         * cache source and 1.0 for DRAM.  Those numbers came from the v2 2x2,
         * where the host placement was established ONCE per cell by
         * bw_holder_start() and then never re-touched -- so the only iMC reads
         * in the window were the device's own.
         *
         * A path1 v3 row has a holder pool that RFOs EVERY LINE it sweeps,
         * continuously, one line ahead of the victim.  That is one iMC read
         * CAS per line by construction, whether or not the device's read is
         * later served from that core's cache.  Measured on the host twin the
         * same evening (log/path1_bw_lat/l2f_host_20260820_2216, cell 0):
         * cas_rd 35.56 M against 44.47 M swept lines.  So `cas_rd/device_op`
         * sits near 1.0 in BOTH cases and the spec's threshold is unreachable
         * in either direction -- exactly the inert-gate failure the
         * --host-hold block above already documents for its own counter.
         *
         * WHAT DOES SEPARATE THE TWO is the SECOND read.  Normalise by the
         * holder's swept lines instead of by device ops:
         *     served by the host core's cache -> 1 CAS per line (the RFO)
         *     served by DRAM (copy destroyed)  -> 2 (the RFO, then the device's
         *                                          own read after the forced
         *                                          writeback)
         * plus this box's AMBIENT traffic, and that term is the one that has
         * to be measured rather than assumed.
         *
         * THE THRESHOLD IS DERIVED FROM A CONTEMPORANEOUS CONTROL, 2026-08-20,
         * ds §7 step 5.  The control is this same cell shape with NO holder
         * pool -- `--row d__s1dram --hint nc --rates off --max-windows 200000`,
         * a plain cold DRAM read on the same node, run minutes apart:
         *
         *   control (cold DRAM, no holders)   cas_rd/op = 1.671, p50 413.2 ns
         *   d1_interD (line held in an L2)    cas_rd/op = 1.714, p50 352.1 ns
         *
         * A cold read's own DRAM access is 1.0 CAS/op by definition, so the
         * control fixes AMBIENT at 0.671 CAS per device op at this op rate.
         * The measured cell is then holder(1.0) + device(D) + 0.671 = 1.714,
         * i.e. D ~ 0: the device took the forward.  Had it gone to DRAM the
         * ratio would have been ~2.7.  The latency says the same thing on its
         * own -- 61 ns below the cold read on the same node -- which is why
         * two independent witnesses agree here.
         *
         * 2.2 splits 1.7 from 2.7.  An EARLIER value of 1.6 was written from a
         * 2026-08-18 ambient estimate of ~0.3 CAS/op and would have rejected
         * the 1.698 cell above -- a cell whose own latency proves the forward
         * happened.  Do not restore it; re-measure the control instead if the
         * box's ambient load changes.  The ratio is RECORDED on every cell
         * either way.
         *
         * AND THE GATE IS ONLY ON THE NEAR ROW.  ds §3.5 sets out two
         * measurements that CONTRADICT each other about what a device RdCurr
         * leaves behind on an S0 host M copy -- the 2026-07-24 single-line
         * probe says the copy survives on both sockets, the 2026-08-20
         * bandwidth 2x2 says an S0 holder's copy is written back and
         * destroyed.  Deciding that is one of the questions this row exists to
         * answer, so d1_interCD RECORDS the ratio and is judged by nothing:
         * ~1 means the forward happened, ~2 means the device read DRAM after a
         * writeback, and BOTH are results. */
        /* AND ONLY UNDER `nc`.  The 1.7-vs-2.7 split above is derived for a
         * RdCurr probe: holder RFO, then either a forward or a writeback plus
         * a DRAM read.  RdShared is a different flow -- the device ALLOCATES,
         * so the line's disposition after the read is not the same question --
         * and the control that fixed the ambient term was an `nc` run.  A
         * threshold with no derivation for the case it judges is not a gate.
         * Measured 2026-08-20 on d1_interD/c: the three `off` repetitions read
         * 1.504, 2.085 and 2.947 per swept line at 813.7 ns, against `nc`'s
         * tight 1.28-1.87 at 353.6 ns.  That spread is a RESULT about the
         * allocating hint, not a failure, and judging one repetition of three
         * invalid would have hidden it. */
        if (c->rate_mops == DBL_RATE_OFF && cfg->interf_group == HI_G_NONE
            && cfg->row->node == 1
            && cfg->hint4 == TGEN_HINT_RD_NC
            && c->hold_covered > 0
            && c->imc_cas_rd_per_swept >= 2.2)
            BAD("imc_cas_rd per swept line %.3f >= 2.2 at the zero-load anchor "
                "-- the device read DRAM after a writeback rather than taking "
                "the forward (ds §5 G6, corrected: the holder pool's own RFO "
                "is 1 CAS/line by construction, so a cache-served cell reads "
                "~1 and a DRAM-served one ~2)",
                c->imc_cas_rd_per_swept);
    } else if (!cfg->row->hdm && cfg->interf_group == HI_G_NONE &&
        /* E8c: THIS IS A READ GATE.  It asks "did the device's read reach
         * DRAM, or was it served from the host LLC", and a full-line WRITE
         * legitimately reads nothing at all -- E5-p0 measured cas_rd/op at
         * 0.03-0.05 for WOWrInvF and 0.04-0.06 for ItoMWr
         * (doc/opened_issues/cha_imc_bottleneck/README.md).  Applying it to a
         * write cell marks every cell INVALID for doing exactly what it
         * should.  The write direction has its own witness below. */
        !cfg->press_write && !cfg->victim_write &&
        c->imc_cas_rd > 0 &&
        (c->d_p0_ar + c->d_p1_ar) >= DBL_IMC_GATE_MIN_OPS &&
        (c->imc_cas_rd_per_op < 0.6 || c->imc_cas_rd_per_op > 1.5))
        BAD("imc_cas_rd/op %.3f outside [0.6, 1.5] — served from host LLC?",
            c->imc_cas_rd_per_op);
#undef BAD
}

/* ------------------------------------------------------------------ */
/* CSV row                                                             */
/* ------------------------------------------------------------------ */

/* ONE emitter for both the ladder cells and the traced cells. They share a
 * schema, and the alternative — a second copy of a forty-argument format
 * string — is how a column silently comes to mean two different things. A
 * traced cell leaves the windowed-latency fields zero and says so in
 * `traced`; a ladder cell leaves the trace fields zero for the same reason. */
static void emit_row(exp_ctx_t *ctx, const cfg_t *cfg, int rep, int cell_no,
                     double rate, const dbl_cell_t *c,
                     double i_gib, uint64_t i_skip, uint64_t i_over)
{
    plat_report_csv_row(ctx->rep,
        "%s,\"%s\",%d,%d,%.3f,%.1f,"
        "%.4f,%.4f,%.3f,"
        "%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,"
        "%d,%d,%.1f,%d,%d,%d,"
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
        "%" PRIu64 ",%.4f,%s,%s,%s,"
        "%d,%d,%d,\"%s\","
        "%s,%.3f,%.4f,%" PRIu64 ",%" PRIu64 ","
        "%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
        "%d,%.4f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.4f,"
        "%.1f,%.1f,%.1f,%u,%u,"
        "%" PRIu64 ",%" PRIu64 ",%.1f,%.1f,%.1f,%" PRIu64 ",%.1f,"
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.4f,"
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%d,%s,"
        "%s,%d,%.4f,%lld,%lld",
        cfg->row->name, cfg->row->target, rep, cell_no, rate, c->cell_ms,
        c->bw_total_gb_s, c->bw_antag_gb_s, c->achieved_mops,
        c->lat_p50, c->lat_p95, c->lat_mean, c->lat_min, c->lat_max, c->lat_little,
        c->win_total, c->win_kept, c->win_merge_med, c->drop_few_ar,
        c->drop_no_antag, c->drop_unsteady,
        c->p0_ar_valid, c->p0_ar_stall, c->d_p0_ar, c->d_p1_ar,
        c->rd_acc, c->rd_max, c->underflow,
        c->imc_cas_rd, c->imc_cas_rd_per_op,
        dbl_status_word(c->br.agg), dbl_status_word(c->br.p0.status),
        dbl_status_word(c->br.p1.status),
        (c->br.p0.cycles_ovfl || c->br.p1.cycles_ovfl),
        c->identities_ok, c->valid, c->why[0] ? c->why : "-",
        HI_GROUP_NAMES[cfg->interf_group], cfg->interf_target, i_gib,
        i_skip, i_over,
        c->cha_ok ? cfg->cha_group_s : "-",
        c->cha[0][0], c->cha[0][1], c->cha[0][2], c->cha[0][3],
        c->cha[1][0], c->cha[1][1], c->cha[1][2], c->cha[1][3],
        c->traced, c->trace_vic_mops,
        c->hdm_ar, c->hdm_r, c->hdm_aw, c->hdm_b, c->hdm_cov,
        c->media_p50, c->media_p25, c->media_p75, c->media_n, c->media_unmatched,
        c->tgen_iss, c->tgen_done, c->pre_p50, c->post_p50, c->total_p50,
        c->cap_lost, c->warm_lat_p50,
        c->hold_covered, c->hold_over, c->hold_done, c->redirty_lines,
        c->imc_cas_rd_per_swept,
        c->p1_ar_valid, c->p1_ar_stall, c->p1_ar_fire_bat, c->bat_cycles,
        c->adm_identity_ok, cfg->victim_hint_word,
        /* GDir bw-lat (ds 2026-08-21 §2.3).  On every non-gdir row press_mode
         * reads "-" and the four numeric columns are 0: there is no pressure
         * MODE there, only the one shape the row was born with. */
        cfg->gdir ? (cfg->press_shared ? "shared" : "unrel") : "-",
        c->press_k, c->press_cover, c->press_lead_min, c->press_lead_end);
}

/* ------------------------------------------------------------------ */
/* HDM single-op smoke                                                 */
/* ------------------------------------------------------------------ */

/*
 * ONE read, serialized, at the HDM base. This exists because misdriving
 * target_hdm wedges the DCOH MSHR and only a power cycle recovers it — not
 * even a CXL reset. Paying one op to find that out beats discovering it 200
 * cells into a sweep.
 */
static int hdm_smoke(tgen_handle_t *h, uint64_t pa, int d2h_bypass, uint8_t hint4)
{
    tgen_config_t c;
    tgen_status_t st = TGEN_STATUS_INVALID;
    uint32_t cycles = 0;

    memset(&c, 0, sizeof(c));
    c.address    = pa;
    c.times      = 1;
    c.stride     = 64;
    c.cache_hint = hint4;
    c.target_hdm = 1;
    c.d2h_bypass = d2h_bypass;

    if (tgen_reset(h) || tgen_check_ready(h) ||
        tgen_set_mode(h, TGEN_MODE_SERIALIZE)) return -1;
    if (tgen_run_timed(h, &c, &st, &cycles) != 0 || st != TGEN_STATUS_SUCCESS) {
        fprintf(stderr, "[hdm-smoke] FAILED at PA 0x%016" PRIx64 " bias=%d: %s\n",
                pa, d2h_bypass, tgen_status_str(st));
        (void)tgen_set_mode(h, 0);
        return -1;
    }
    (void)tgen_set_mode(h, 0);
    printf("[hdm-smoke] ok: PA 0x%016" PRIx64 " bias=%d %u cycles (%" PRIu64 " ns)\n",
           pa, d2h_bypass, cycles, tgen_cycles_to_ns(cycles));
    return 0;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    cfg_t cfg;
    exp_ctx_t *ctx;
    tgen_handle_t h;
    bw_buf_t *buf = NULL;
    bw_imc_t *imc = NULL;
    plat_cha_t *cha = NULL;
    dbl_win_t *wins = NULL;
    bw_buf_t *ibuf = NULL;                  /* the unrel_* arena            */
    hi_interf_pool_t ipool;
    int have_pool = 0;
    hi_interf_counts_t ic0, ic1;
    /* path1 v3: the holder pool (an ahead_wr sweep with the sweeper cap
     * lifted) and the re-dirty pool that keeps port 0's active set host-M. */
    hi_interf_pool_t hpool;
    int have_hold = 0;
    hi_interf_counts_t hc0, hc1;
    dbl_rd_ctl_t     rdctl;
    dbl_rd_worker_t *rdw = NULL;
    int              nrdw = 0;
    uint64_t antag_pa, victim_pa, antag_lines, victim_lines;
    int rep, ri, rc = 1, opened = 0, cell_no = 0;
    plat_cha_sampler_t *cha_smp = NULL;
    hdm_drain_t *drain = NULL;
    long long    delta_lines = 0;
    int          have_delta = 0;

    memset(&cfg, 0, sizeof(cfg));
    memset(&rdctl, 0, sizeof(rdctl));
    cfg.bdf         = "0000:bd:00.1";
    cfg.row_name    = "d__s1dram";
    /* NULL / -1 = "resolve from --row" below.  The path1 v3 rows have their
     * own ladder (ds §3.5: the single-port ceiling is ~400 Mops/s and the top
     * of the x axis has to match path2's device panels) and their own cell
     * length (ds §3.2 sizes the victim region against a 2 s window). */
    cfg.rates_s     = NULL;
    cfg.hint_s      = "shared";
    cfg.victim_hint_s = "inherit";
    cfg.press_mode_s      = "unrel";
    /* 2048 lines = 128 KiB.  TWO OPPOSING CONSTRAINTS, and this sits between
     * them.  Too big and the covered line is evicted from the ~4096-line DCOH
     * before port 1 arrives -- port 1 allocates one line per read, so a lead of
     * L lines means port 1 has itself installed L lines in the meantime.  Too
     * small and open-loop rate drift eats it: the 2026-08-21 smoke measured the
     * two cursors drifting 0.22-0.30 % of the walk, so a 1024-line lead
     * inverted after ~460 k lines.  The cure for the drift is a SHORTER CELL
     * (--max-windows), not a bigger lead. */
    cfg.press_lead_lines  = 2048;
    cfg.probe_mops        = 0.0;   /* 0 = self-calibrate from the `off` cell */
    cfg.reps        = 3;
    cfg.duration_s  = -1.0;
    cfg.ws_bytes    = 1LL << 30;
    cfg.victim_frac = 0.25;
    cfg.max_windows = 20000;
    cfg.pin_uncore  = 1;
    cfg.interf_group_s = "none";
    cfg.interf_cpus_s  = NULL;
    cfg.interf_target  = 2.0;
    cfg.interf_threads = -1;
    cfg.interf_bytes   = 256LL << 20;
    cfg.wb_blocks      = 2;
    cfg.w_in_blocks    = 1;
    cfg.wa_blocks      = -1;      /* -1 = resolve from --row below */
    cfg.cha_group_s    = "none";
    cfg.trace_rates_s  = NULL;
    /* 10 Kops/s, set from a MEASURED ceiling rather than a guessed one.
     *
     * The first hardware run showed the drain sustaining ~50 K beats/s, not
     * the 150-200 K estimated from MMIO latency. And a SOLO traced cell drains
     * two frames at once: one device op makes two TGEN beats (issue+complete)
     * plus, at this platform's 128 B media granule, half an AR and half an R.
     * So the beat rate is ~3x the op rate, and 10 Kops/s puts the solo cell at
     * ~30 K beats/s -- comfortably inside the ceiling, with the loaded cell
     * (TGEN frame off) at a third of that.
     *
     * The margin is deliberate: neither ring has a drop counter, so the only
     * way to learn the pace was too high is the coverage ratio, after the
     * fact, on a cell already spent. */
    cfg.trace_vic_mops = 0.01;
    cfg.trace_secs     = 2.0;
    cfg.trace_cap      = 1 << 18;
    cfg.trace_window_lines = 0;
    cfg.host_hold      = "none";
    /* NULL / -1 = "resolve from --row", so a path1 v3 command line only has
     * to name the row and every placement comes from DBL_ROWS. */
    cfg.holder_cpus_s  = NULL;
    cfg.redirty_cpus_s = NULL;
    cfg.poll_cpu       = -1;
    cfg.press_bytes    = 8LL << 20;

    static const plat_opt_t OPTS[] = {
        { "bdf",         PLAT_OPT_STR,  NULL, "device BDF (default 0000:bd:00.1)" },
        { "row",         PLAT_OPT_STR,  NULL, "d__s1dram | d__s0dram | d__hdm_hb | d__hdm_db" },
        { "rates",       PLAT_OPT_STR,  NULL, "comma ladder of per-engine offered load in Mops/s; 0 = unpaced, off = no antagonist (the zero-load anchor)" },
        { "hint",        PLAT_OPT_STR,  NULL, "PORT 0's CXL.cache intent: nc | shared | owned (default shared), or the E8c write names wr_nc (WOWrInvF) | wr_owned (RdOwnNoData) | wr_nc_push (ItoMWr).  A write stream cannot use TGEN_MODE_PRESSURE -- the RTL refuses cache_hint[4] -- so it runs as a plain ISSUE task sized to the arena and the cell ends when that pass does." },
        { "reps",        PLAT_OPT_INT,  NULL, "repeats of the whole rate ladder (default 3)" },
        { "duration-s",  PLAT_OPT_DBL,  NULL, "target cell length, capped by the region (default 1.0)" },
        { "ws-bytes",    PLAT_OPT_U64,  NULL, "total buffer bytes (default 1G)" },
        { "victim-frac", PLAT_OPT_DBL,  NULL, "share of the buffer given to the victim (default 0.25)" },
        { "max-windows", PLAT_OPT_INT,  NULL, "sampling windows per cell (default 20000)" },
        { "pin-uncore",  PLAT_OPT_INT,  NULL, "1 = pin the uncore ratio to 0x17 (default 1)" },
        { "hdm-smoke",   PLAT_OPT_FLAG, NULL, "run only the single-op HDM check and exit" },
        { "no-flush",    PLAT_OPT_FLAG, NULL, "skip the per-rep clflush of the buffer" },
        { "allow-dimma1-risk", PLAT_OPT_FLAG, NULL, "NO-OP since 2026-08-20. It used to override the d__s1dram refusal; that refusal is gone because the host resets were traced to the device's Device Bias implementation, not to DIMMA1 (doc/opened_issues/hdm_db_nc_host_reset.md). Kept so older campaign scripts still parse." },
        { "allow-hdm-db-nc-risk", PLAT_OPT_FLAG, NULL, "override the d__hdm_db + nc refusal — that combination hard-reset the host twice on 2026-08-18/19 (doc/opened_issues/hdm_db_nc_host_reset.md)" },
        /* APPEND ONLY below this line: opts[i].dst is wired by POSITION and
         * nothing checks the pairing, so an option inserted mid-table rebinds
         * every later one with no compiler warning. */
        { "interf-group", PLAT_OPT_STR, NULL, "host interferer against the victim's OWN address range: none (default) | unrel_rd | unrel_wr | behind_rd | behind_wr | inwin_rd | inwin_wr | ahead_rd | ahead_wr" },
        { "interf-cpus",  PLAT_OPT_STR, NULL, "cpu list for the interferer pool, e.g. 4-19; required unless --interf-group none" },
        { "interf-target", PLAT_OPT_DBL, NULL, "interferer aggregate rate in GiB/s (default 2.0); <0 = unpaced" },
        { "interf-threads", PLAT_OPT_INT, NULL, "interferer pool size (default 16)" },
        { "interf-bytes", PLAT_OPT_U64, NULL, "the unrel_* arena, allocated on the row's own node (default 256M)" },
        { "wb-blocks",    PLAT_OPT_INT, NULL, "behind window Wb, in 2 MiB blocks (default 2)" },
        { "w-in-blocks",  PLAT_OPT_INT, NULL, "inwin window W_in, in 2 MiB blocks (default 1)" },
        { "wa-blocks",    PLAT_OPT_INT, NULL, "ahead window Wa, in 2 MiB blocks (default 4)" },
        { "cha-group",    PLAT_OPT_STR, NULL, "CHA PMON group sampled around every cell: none (default) | torq | prq | torq_cxl | prq_occ | all_occ | prq_opc:<hex,..> (match+premorph) | prq_opcM: (MATCH_OPC only) | prq_opcP: (PREMORPH_OPC only) | prq_opc_occ:<hex>. MEASURED 2026-08-21 (admission-split ds s13): NO opcode value matches PRQ_NON_IOSF entries on counters 0-2 (0x100-0x1ff swept plus 16 IDI candidates, all three enable-bit settings), and counter 3 ignores the filter when one enable bit is set -- its count is ALL PRQ inserts, not a match. Kept as the record; use the 4096-line no-eviction method (ds s13.6) to separate RdShared from CleanEvict. One occupancy event exists per group (ctr0-only), so a decomposition needs one run per group." },
        { "trace-rates",  PLAT_OPT_STR, NULL, "extra per-op media-traced cells at these rates (same tokens as --rates), HDM rows only; default none" },
        { "trace-vic-mops", PLAT_OPT_DBL, NULL, "victim pace inside a traced cell, Mops/s (default 0.02) — the trace drains over MMIO and the rings do not report drops" },
        { "trace-secs",   PLAT_OPT_DBL, NULL, "traced cell length in seconds (default 2.0)" },
        { "trace-cap",    PLAT_OPT_INT, NULL, "captured beats per traced cell (default 262144)" },
        { "trace-tgen-load", PLAT_OPT_FLAG, NULL, "ALSO drain the TGEN self-report frame in a LOADED traced cell. Diagnostic: that ring has no address filter and port 0 floods it, so this measures how many victim beats survive rather than assuming none do." },
        { "trace-window-lines", PLAT_OPT_INT, NULL, "sweep this many lines CYCLICALLY in a traced cell instead of walking forward once (0 = default). Sized against the DCOH capacity (4096 lines = 256 KiB): 8192 is 2x it, where a cyclic sweep evicts every line before its reuse." },
        { "hit",          PLAT_OPT_FLAG, NULL, "path1: hold the working set inside the 256 KiB DCOH cache and measure a device cache HIT. Requires --ws-bytes <= 192K, forces the per-rep flush, adds a warm pass per cell, and inverts the iMC gate (cas/op must be ~0). Host-attached rows only" },
        { "host-hold",    PLAT_OPT_STR,  NULL, "path1 for the DEVICE panels: a bw_host setup string (host_dirty_split:k:cpus | host_llc_split:k:cpus | host_dirty:C | host_llc:C ...) re-established before EVERY cell, so k host cores hold the device's whole working set in a named host cache level. Forces --hint nc (an allocating hint makes the device answer itself and the host placement stops mattering), makes the antagonist wrap, and turns the iMC gate upside down: cas/op must be LOW because the source is a cache. Host-attached rows only. Default none" },
        { "holder-cpus",  PLAT_OPT_STR,  NULL, "path1 v3 rows only: the HOLDER pool's cpu list. An ahead_wr sweep slaved to the victim's AR cursor writes each line just before port 1 reads it, so the device read is a forward out of that core's L2. Defaults to the --row's own list." },
        { "redirty-cpus", PLAT_OPT_STR,  NULL, "path1 v3 rows only: the cores that loop stores over PORT 0's active set, one contiguous slice each, so the pressure stays a host-held-line pressure at every rate rung. Defaults to the --row's own list." },
        { "poll-cpu",     PLAT_OPT_INT,  NULL, "path1 v3 rows only: the cpu this process's BSTAT polling loop is pinned to. It must NOT be on the holder socket -- a poll thread on the probe's own core added 5 ns in v2. Defaults to the --row's own cpu." },
        { "press-bytes",  PLAT_OPT_U64,  NULL, "path1 v3 rows only: PORT 0's wrapping active set, carved off the front of --ws-bytes (default 8M). It must stay inside the re-dirty cores' combined L2: 8 MiB over 8 cores is 1 MiB each." },
        { "victim-hint",  PLAT_OPT_STR,  NULL, "admission split (ds 2026-08-21): PORT 1's cache hint, so the serialized victim can read with a different hint from the port-0 stream. inherit (default) = same as --hint | nc | shared | the E8c write names wr_nc | wr_owned | wr_nc_push.  A write victim switches its BSTAT window from AR_FIRE to AW_FIRE, because a write task fires no AR. Refused together with --trace-rates, --hit, --host-hold and the path1 v3 rows, whose hint semantics are their own." },
        { "press-mode",   PLAT_OPT_STR,  NULL, "gdir_* rows only: where PORT 0 draws its addresses. unrel (default) = its own disjoint region, the structural-load curve. shared = PORT 1's OWN region, a fixed lead ahead of it, with a stride -- the same-address curve. In shared mode each --rates entry is the COVERAGE DENOMINATOR k (port 0 strides k lines and touches 1/k of them), not a rate: the rate follows from k as probe_mops/k, which is what holds the lead constant." },
        { "press-lead-lines", PLAT_OPT_INT, NULL, "gdir_* --press-mode shared: how far ahead of port 1 port 0 starts, in 64 B LINES (default 1024 = 64 KiB). This is the AGE of a touched line when the probe reaches it, and on the device side it is the parameter that decides whether coverage can do anything at all: with an allocating --hint the touched line lands in the DCOH, which holds ~4096 lines, so a lead of one 2 MiB block (32768 lines) guarantees the line is evicted again before port 1 arrives." },
        { "probe-mops",   PLAT_OPT_DBL,  NULL, "gdir_* --press-mode shared: the UNLOADED port-1 issue rate the port-0 pacing is derived from. 0 (default) = self-calibrate from this row's own `off` cell, which must therefore be first in --rates." },
        { NULL, 0, NULL, NULL }
    };
    plat_opt_t opts[sizeof(OPTS) / sizeof(OPTS[0])];
    memcpy(opts, OPTS, sizeof(opts));
    opts[0].dst  = &cfg.bdf;
    opts[1].dst  = &cfg.row_name;
    opts[2].dst  = &cfg.rates_s;
    opts[3].dst  = &cfg.hint_s;
    opts[4].dst  = &cfg.reps;
    opts[5].dst  = &cfg.duration_s;
    opts[6].dst  = &cfg.ws_bytes;
    opts[7].dst  = &cfg.victim_frac;
    opts[8].dst  = &cfg.max_windows;
    opts[9].dst  = &cfg.pin_uncore;
    opts[10].dst = &cfg.hdm_smoke;
    opts[11].dst = &cfg.no_flush;
    opts[12].dst = &cfg.allow_dimma1_risk;
    opts[13].dst = &cfg.allow_hdm_db_nc_risk;
    opts[14].dst = &cfg.interf_group_s;
    opts[15].dst = &cfg.interf_cpus_s;
    opts[16].dst = &cfg.interf_target;
    opts[17].dst = &cfg.interf_threads;
    opts[18].dst = &cfg.interf_bytes;
    opts[19].dst = &cfg.wb_blocks;
    opts[20].dst = &cfg.w_in_blocks;
    opts[21].dst = &cfg.wa_blocks;
    opts[22].dst = &cfg.cha_group_s;
    opts[23].dst = &cfg.trace_rates_s;
    opts[24].dst = &cfg.trace_vic_mops;
    opts[25].dst = &cfg.trace_secs;
    opts[26].dst = &cfg.trace_cap;
    opts[27].dst = &cfg.trace_tgen_load;
    opts[28].dst = &cfg.trace_window_lines;
    opts[29].dst = &cfg.hit;
    opts[30].dst = &cfg.host_hold;
    opts[31].dst = &cfg.holder_cpus_s;
    opts[32].dst = &cfg.redirty_cpus_s;
    opts[33].dst = &cfg.poll_cpu;
    opts[34].dst = &cfg.press_bytes;
    opts[35].dst = &cfg.victim_hint_s;
    opts[36].dst = &cfg.press_mode_s;
    opts[37].dst = &cfg.press_lead_lines;
    opts[38].dst = &cfg.probe_mops;

    static const plat_pre_cfg_t PRE = {
        .need_root = 1, .need_msr = 1, .need_bar = 1,
        .bdf = NULL, .unfreeze_pmon = 1
    };

    ctx = exp_init(argc, argv, "device_bw_lat_probe",
                   "device-side bandwidth-latency curve (port 0 loads, "
                   "port 1 is a serialized latency victim)",
                   opts, &PRE);
    if (!ctx) return 1;

    dbl_win_idx_init();

    cfg.row = dbl_row_find(cfg.row_name);
    if (!cfg.row) {
        fprintf(stderr, "REFUSED: unknown --row %s\n", cfg.row_name);
        goto out;
    }
    /* THE DIMMA1 GUARD. This row streams ~8 GB/s of device reads over 1 GiB of
     * host DRAM on node 1 for tens of seconds, and it has twice ended with the
     * host gone: 2026-08-17 23:41 and 2026-08-18 00:47, no shutdown record and
     * no kernel message, with the BMC SEL carrying
     * `Memory | Uncorrectable ECC (@DIMMA1(CPU2))` at both timestamps and
     * nowhere else in its history. DIMMA1 sits on socket 1, which is exactly
     * what this row reads.
     *
     * IT IS NOT DETERMINISTIC — the same command completed at 23:29 — so a
     * successful run is not evidence that it is safe now. The cause is not
     * settled (bad cell vs poisoned line arriving over CXL.cache), and the
     * discriminator is a HOST-ONLY node-1 pressure run, not another pass of
     * this one. Refuse by default and make the override say what it costs. */
    /* --row d__s1dram: NO LONGER REFUSED (2026-08-20). The two resets that
     * disabled it are now attributed to the device's Device Bias
     * implementation, not to node-1 DRAM; see
     * doc/opened_issues/hdm_db_nc_host_reset.md's closing note. The flag
     * --allow-dimma1-risk is kept as a no-op so the campaign scripts that
     * still pass it keep parsing. */
    if (0) {
        fprintf(stderr,
            "REFUSED: --row d__s1dram is disabled (CLAUDE.md gotcha).\n"
            "  It hard-reset this host on 2026-08-17 23:41 and 2026-08-18 00:47;\n"
            "  the BMC SEL logged Uncorrectable ECC (@DIMMA1(CPU2)) both times,\n"
            "  the only two memory events in the whole log. Failure is NOT\n"
            "  deterministic, so a clean run proves nothing.\n"
            "  A complete, gate-passing dataset for this row already exists:\n"
            "    log/device_bw_lat/s1dram_20260817_2329/ (57/57 cells valid)\n"
            "  Use that. --row d__s0dram and both --row d__hdm_* never touch\n"
            "  that DIMM. Pass --allow-dimma1-risk only if you accept a reset.\n");
        goto out;
    }

    cfg.hint4 = parse_hint(cfg.hint_s);
    if (cfg.hint4 == 0xFFu) {
        fprintf(stderr, "REFUSED: unknown --hint %s\n", cfg.hint_s);
        goto out;
    }
    cfg.press_write = dbl_hint_is_write(cfg.hint_s);   /* E8c */

    /* Placeholder replaced below: the BSTAT channel choice needs both
     * directions, so it is redone after --victim-hint resolves. */
    /* --victim-hint (ds 2026-08-21 §2, §3).  "inherit" keeps every earlier
     * run byte-identical: port 1 reads with the stream's hint.  The three
     * modes below give port 1 a hint meaning of their own (path1 v3 forces
     * port 0 to nc; --hit and --host-hold define the hint as the thing under
     * test), so a second hint knob there is refused, not merged. */
    if (!strcmp(cfg.victim_hint_s, "inherit")) {
        cfg.victim_hint4  = cfg.hint4;
        cfg.victim_write  = cfg.press_write;
    } else {
        cfg.victim_hint4 = parse_hint(cfg.victim_hint_s);
        cfg.victim_write = dbl_hint_is_write(cfg.victim_hint_s);   /* E8c */
        if (cfg.victim_hint4 == 0xFFu
            || (!cfg.victim_write && cfg.victim_hint4 == TGEN_HINT_RD_OWNED)) {
            fprintf(stderr, "REFUSED: --victim-hint %s (inherit | nc | shared | "
                    "wr_nc | wr_owned | wr_nc_push)\n", cfg.victim_hint_s);
            goto out;
        }
        if (cfg.trace_rates_s || cfg.hit
            || (cfg.host_hold && strcmp(cfg.host_hold, "none") != 0)
            || (cfg.row->l2f && !cfg.victim_write)) {
            /* E8c opens ONE hole in this refusal: a path1 v3 row with a WRITE
             * victim.  The reason the row refused a second hint knob is that
             * it forces port 0 to nc and defines port 1's hint as the thing
             * under test -- which is a statement about the READ family.  The
             * write ladder needs exactly this combination (port 1 writes a
             * line the holder pool keeps M) and cannot express it any other
             * way. */
            fprintf(stderr, "REFUSED: --victim-hint cannot be combined with "
                    "--trace-rates, --hit, --host-hold or a path1 v3 READ row\n");
            goto out;
        }
    }
    cfg.victim_hint_word =
        cfg.victim_write
            ? ((cfg.victim_hint4 == TGEN_HINT_WR_NC)      ? "wr_nc" :
               (cfg.victim_hint4 == TGEN_HINT_WR_OWNED)   ? "wr_owned"
                                                          : "wr_nc_push")
            : ((cfg.victim_hint4 == TGEN_HINT_RD_NC)      ? "nc" :
               (cfg.victim_hint4 == TGEN_HINT_RD_SHARED)  ? "shared" : "owned");
    /* E8c: NOW both directions are known, so the BSTAT window can pick AR or
     * AW per port.  dbl_win_idx_init() above ran before --hint was parsed and
     * defaulted both to AR; on a write cell that would divide the cycle count
     * by an AR count of zero. */
    dbl_win_idx_init_dirs(cfg.victim_write, cfg.press_write);

    /* The node-1 warning that used to sit here is GONE (2026-08-20): reading
     * node-1 DRAM is an ordinary operation, and the host resets belong to the
     * device's Device Bias implementation. See
     * doc/opened_issues/hdm_db_nc_host_reset.md. */

    /* ---- path1 v3 resolution and refusals (ds §2, §3.5) ---------------- */
    cfg.l2f  = cfg.row->l2f;
    cfg.gdir = cfg.row->gdir;
    /* ---- the GDir rows (ds 2026-08-21 §2.3) ---------------------------- */
    if (cfg.gdir) {
        if (!strcmp(cfg.press_mode_s, "shared"))      cfg.press_shared = 1;
        else if (!strcmp(cfg.press_mode_s, "unrel"))  cfg.press_shared = 0;
        else {
            fprintf(stderr, "REFUSED: --press-mode %s (unrel|shared)\n",
                    cfg.press_mode_s);
            goto out;
        }
        if (cfg.press_lead_lines < 1) {
            fprintf(stderr, "REFUSED: --press-lead-lines must be >= 1 "
                    "(a zero lead puts port 0 on lines port 1 has reached)\n");
            goto out;
        }
    } else if (strcmp(cfg.press_mode_s, "unrel") != 0) {
        fprintf(stderr, "REFUSED: --press-mode is a gdir_* option and --row %s "
                "is not one\n", cfg.row_name);
        goto out;
    }
    /* Wa is a HEAD-START knob for an ahead_* interferer and a CAPACITY knob
     * for a holder pool -- the per-holder pending footprint is Wa x 2 MiB /
     * holders -- so the two families want different defaults (ds §4). */
    if (cfg.wa_blocks < 0) cfg.wa_blocks = cfg.l2f ? 2 : 4;
    if (!cfg.rates_s)
        cfg.rates_s = (cfg.gdir && cfg.press_shared)
                          /* k, not Mops: coverage 1, 1/2, 1/4 ... 1/32 */
                          ? "off,1,2,4,8,16,32"
                    : cfg.l2f ? "off,25,50,100,200,300,0"
                              : "off,2,5,10,20,30,45,60,75,90,105,115,125,0";
    if (cfg.duration_s < 0.0)     cfg.duration_s     = cfg.l2f ? 2.0 : 1.0;
    if (cfg.interf_threads < 0)   cfg.interf_threads = cfg.l2f ? 4 : 16;
    if (cfg.l2f) {
        if (!cfg.holder_cpus_s)  cfg.holder_cpus_s  = cfg.row->holder_cpus;
        if (!cfg.redirty_cpus_s) cfg.redirty_cpus_s = cfg.row->redirty_cpus;
        if (!cfg.interf_cpus_s)  cfg.interf_cpus_s  = cfg.row->interf_cpus;
        if (cfg.poll_cpu < 0)    cfg.poll_cpu       = cfg.row->poll_cpu;
        /* --hit and --host-hold name two OTHER caches (the DCOH and a host
         * level placed once per cell); all three would fight over the same
         * region and the same engines. */
        if (cfg.hit
            || (cfg.host_hold && strcmp(cfg.host_hold, "none") != 0)) {
            fprintf(stderr, "REFUSED: --row %s already holds the victim's "
                    "lines in host L2 through its holder pool; --hit (the "
                    "DCOH) and --host-hold (a one-shot host placement) are "
                    "two other answers to the same question and cannot share "
                    "a run\n", cfg.row->name);
            goto out;
        }
        cfg.nhcpu = parse_cpulist(cfg.holder_cpus_s, cfg.hcpu, DBL_MAX_ICPU);
        cfg.nrcpu = parse_cpulist(cfg.redirty_cpus_s, cfg.rcpu, DBL_MAX_ICPU);
        if (cfg.nhcpu < 1 || cfg.nrcpu < 1) {
            fprintf(stderr, "REFUSED: cannot parse --holder-cpus \"%s\" / "
                    "--redirty-cpus \"%s\"\n",
                    cfg.holder_cpus_s ? cfg.holder_cpus_s : "",
                    cfg.redirty_cpus_s ? cfg.redirty_cpus_s : "");
            goto out;
        }
        if (cfg.poll_cpu < 0) {
            fprintf(stderr, "REFUSED: --poll-cpu is required on --row %s "
                    "(a polling thread that lands on a holder core steals the "
                    "cache the probe reads from)\n", cfg.row->name);
            goto out;
        }
        /* ds §2: the per-holder pending footprint is Wa blocks striped over
         * the holders and must fit one L2.  Above 512 KiB the lines spill to
         * LLC and the row measures an LLC hit under an L2 label. */
        cfg.holder_share_kib = (double)cfg.wa_blocks
                             * (double)(HI_BLOCK_BYTES >> 10)
                             / (double)cfg.nhcpu;
        if (cfg.holder_share_kib > 512.0) {
            fprintf(stderr, "REFUSED: %d holders x Wa=%d blocks leaves %.1f "
                    "KiB pending per holder, over the 512 KiB L2 cap (ds §2). "
                    "Add holders or drop --wa-blocks.\n",
                    cfg.nhcpu, cfg.wa_blocks, cfg.holder_share_kib);
            goto out;
        }
        /* PORT 0's active set has to stay inside the re-dirty cores' L2 as
         * well, or the loop streams DRAM instead of re-dirtying a resident
         * copy and the x axis becomes memory bandwidth. */
        {
            double per_core_kib = (double)cfg.press_bytes
                                / 1024.0 / (double)cfg.nrcpu;
            if (cfg.press_bytes <= 0
                || cfg.press_bytes % (long long)HI_LINE != 0) {
                fprintf(stderr, "REFUSED: --press-bytes must be a positive "
                        "multiple of 64 B\n");
                goto out;
            }
            if (per_core_kib > 2048.0) {
                fprintf(stderr, "REFUSED: --press-bytes %lld over %d re-dirty "
                        "cores is %.0f KiB each, past this part's 2 MiB L2 -- "
                        "the loop would stream memory instead of re-dirtying "
                        "a resident copy (ds §3.5)\n",
                        cfg.press_bytes, cfg.nrcpu, per_core_kib);
                goto out;
            }
            if (cfg.press_bytes >= cfg.ws_bytes / 2) {
                fprintf(stderr, "REFUSED: --press-bytes %lld leaves too little "
                        "of --ws-bytes %lld for the victim region; ds §3.2 "
                        "sizes it at ~1 GiB against a 2 s window\n",
                        cfg.press_bytes, cfg.ws_bytes);
                goto out;
            }
        }
        /* No role may share a cpu with another, and none of them may be the
         * polling thread. */
        {
            int all[3 * DBL_MAX_ICPU + 1], n = 0;
            all[n++] = cfg.poll_cpu;
            for (int i = 0; i < cfg.nhcpu; i++) all[n++] = cfg.hcpu[i];
            for (int i = 0; i < cfg.nrcpu; i++) all[n++] = cfg.rcpu[i];
            if (cfg.interf_group_s && strcmp(cfg.interf_group_s, "none")) {
                int ic[DBL_MAX_ICPU];
                int ni = parse_cpulist(cfg.interf_cpus_s, ic, DBL_MAX_ICPU);
                for (int i = 0; i < ni && n < 3 * DBL_MAX_ICPU; i++)
                    all[n++] = ic[i];
            }
            for (int i = 0; i < n; i++)
                for (int j = i + 1; j < n; j++)
                    if (all[i] == all[j]) {
                        fprintf(stderr, "REFUSED: cpu %d appears in more than "
                                "one role (poll / holder / re-dirty / "
                                "interferer)\n", all[i]);
                        goto out;
                    }
        }
    } else if (cfg.holder_cpus_s || cfg.redirty_cpus_s || cfg.poll_cpu >= 0) {
        fprintf(stderr, "REFUSED: --holder-cpus / --redirty-cpus / --poll-cpu "
                "are path1 v3 options and --row %s has no holder pool\n",
                cfg.row->name);
        goto out;
    }

    /* THE SECOND HOST-KILLER. Widened 2026-08-19 from `db + nc` to the
     * WHOLE ROW, at any hint -- CLAUDE.md and hdm_db_nc_host_reset.md
     * §4.8 both already described the wider guard after crash 6, but the
     * code still carried the narrow one, so a reader who trusted either
     * document got no protection from `--hint shared` -- which is exactly
     * what crashes 3 and 6 were.
     *
     * The original narrow finding, kept because the bisection uses it:
     * `--row d__hdm_db --hint nc`
     * -- device-bias HDM (d2h_bypass=1) read with the non-allocating RdCurr
     * hint -- took the host down with no shutdown record TWICE IN A ROW, on
     * 2026-08-18 22:53:13 and 2026-08-19 00:01:51, 20 s and 52 s into the run.
     *
     * It is the COMBINATION. In both episodes the three runs immediately
     * before it passed clean, including d__hdm_hb + nc (same hint, host bias)
     * and d__hdm_db + shared (same bias, allocating hint).
     *
     * And it used to work: the same row, hint, rates and reps completed
     * 45/45 valid cells at git d459c7ca (log/device_bw_lat/nc_hdm_db_0249/),
     * which is where the paper's summary_nc_d__hdm_db.csv comes from. So this
     * is very likely a regression in the ~1140 uncommitted lines this file
     * has gained since -- but it is not proven, and each attempt to prove it
     * costs one host reset.
     *
     * Full evidence, the ruled-out causes, and the bisection order:
     *   doc/opened_issues/hdm_db_nc_host_reset.md
     *
     * Pass --allow-hdm-db-nc-risk to run it deliberately (that is what the
     * debugging session is for).
     *
     * The guard no longer reads cfg.hint4, so it would now be correct
     * anywhere after the row lookup. It stays here because the refusal
     * message names hints, and because a future narrowing back to a
     * hint-specific test would silently break if moved above parse_hint()
     * (TGEN_HINT_RD_NC is 0x0, so an unparsed cfg.hint4 matches nc). */
    if (!strcmp(cfg.row->name, "d__hdm_db") && !cfg.allow_hdm_db_nc_risk) {
        fprintf(stderr,
            "REFUSED: --row d__hdm_db is disabled, at ANY hint.\n"
            "  This row has hard-reset the host FOUR times, none with a\n"
            "  shutdown record or a kernel message:\n"
            "    crash 3  2026-08-18 01:24:54  shared, no interferer\n"
            "    crash 4  2026-08-18 22:53:13  nc,     no interferer\n"
            "    crash 5  2026-08-19 00:01:51  nc,     no interferer\n"
            "    crash 6  2026-08-19 02:17:56  shared, WITH a behind_rd pool\n"
            "  The hint is NOT the invariant and neither is the interferer:\n"
            "  crashes 3 and 6 were the allocating hint. The invariant is the\n"
            "  ROW. It is also not deterministic -- crash 6 came 22 s after\n"
            "  the identical command's second clean pass of the same batch --\n"
            "  so a run that completes proves nothing.\n"
            "  Frozen gate-passing data already exists:\n"
            "    log/device_bw_lat/nc_hdm_db_0249/ (45/45 cells valid)\n"
            "  Evidence, the five-crash timeline and the bisection order:\n"
            "    doc/opened_issues/hdm_db_nc_host_reset.md\n"
            "  Pass --allow-hdm-db-nc-risk ONLY in a deliberate debugging\n"
            "  session, and ONLY with the breadcrumb wrapper from that\n"
            "  document's section 5 step 0 -- crash 6 cost a diagnosis\n"
            "  because it ran without one.\n");
        goto out;
    }

    cfg.nrates = parse_rates(cfg.rates_s, cfg.rates, DBL_MAX_RATES);
    if (cfg.nrates <= 0) {
        fprintf(stderr, "REFUSED: could not parse --rates '%s'\n", cfg.rates_s);
        goto out;
    }
    /* In `shared` mode every --rates entry is the coverage denominator k, so
     * the sentinels a rate ladder carries do not apply: 0 means "unpaced",
     * which has no meaning for a stride, and a fractional k is not a stride at
     * all.  Refuse rather than silently rounding -- a k of 0 would program a
     * stride of 0 and park port 0 on one line for the whole cell. */
    if (cfg.gdir && cfg.press_shared) {
        int i;
        for (i = 0; i < cfg.nrates; i++) {
            double v = cfg.rates[i];
            if (v == DBL_RATE_OFF) continue;
            if (v < 1.0 || v > 1024.0 || v != (double)(int)(v + 0.5)) {
                fprintf(stderr,
                    "REFUSED: --press-mode shared reads each --rates entry as "
                    "the coverage denominator k (an integer 1..1024, coverage "
                    "= 1/k); '%g' is not one.\n"
                    "  `off` still means no pressure at all, and it must be "
                    "FIRST so --probe-mops can self-calibrate from it.\n", v);
                goto out;
            }
        }
        if (cfg.rates[0] != DBL_RATE_OFF && cfg.probe_mops <= 0.0) {
            fprintf(stderr, "REFUSED: --press-mode shared needs either `off` "
                    "as the first --rates entry or an explicit --probe-mops\n");
            goto out;
        }
    }
    if (cfg.victim_frac <= 0.05 || cfg.victim_frac >= 0.9) {
        fprintf(stderr, "REFUSED: --victim-frac %.3f outside (0.05, 0.9)\n",
                cfg.victim_frac);
        goto out;
    }
    if (cfg.max_windows < 1 || cfg.max_windows > DBL_MAX_WINDOWS) {
        fprintf(stderr, "REFUSED: --max-windows out of range\n");
        goto out;
    }
    cfg.host_hold_on = cfg.host_hold && strcmp(cfg.host_hold, "none") != 0;
    if (cfg.host_hold_on) {
        if (cfg.hit) {
            fprintf(stderr, "REFUSED: --hit and --host-hold name two "
                    "DIFFERENT caches. --hit holds the set in the DEVICE's "
                    "256 KiB DCOH; --host-hold holds it in a HOST core's "
                    "hierarchy and needs a hint that stops the device taking "
                    "a copy. Pick one\n");
            goto out;
        }
        if (bw_setup_valid(cfg.host_hold) != 0) {   /* 0 == accepted */
            fprintf(stderr, "REFUSED: --host-hold '%s' is not a bw_host setup "
                    "string (see include/bandwidth/bw_host.h)\n",
                    cfg.host_hold);
            goto out;
        }
        if (cfg.row && cfg.row->hdm) {
            fprintf(stderr, "REFUSED: --host-hold is host-attached rows only. "
                    "An HDM line held in a host cache is a different "
                    "experiment and the iMC witness does not see HDM media\n");
            goto out;
        }
        /* THE HINT IS NOT A PREFERENCE HERE.  With an allocating hint the
         * device caches the line on the first pass and every later pass is a
         * DCOH hit, so the host placement stops being the source and the row
         * silently measures the device cache instead.  That is not a
         * prediction: under `shared` and `owned`, four different host
         * placements (host_dirty:4, host_llc:4, host_dirty:36, host_llc:36)
         * return byte-identical rates in log/bw_srcurve_all.csv, with the
         * knee at the DCOH's capacity rather than at any host cache's size.
         * RdCurr (`nc`) never allocates, so the host keeps the line. */
        if (strcmp(cfg.hint_s, "nc")) {
            fprintf(stderr, "REFUSED: --host-hold needs --hint nc. With an "
                    "allocating hint the device caches the line on the first "
                    "pass and answers itself from the DCOH thereafter, so the "
                    "host placement stops mattering (measured: shared/owned "
                    "give byte-identical rates across four different host "
                    "placements)\n");
            goto out;
        }
        /* Same shape requirement --hit has, for the same reason: the working
         * set is host-cache-sized, so an antagonist that walked it once would
         * be done inside a single BSTAT shutter.  It has to WRAP. */
        {
            tgen_pressure_cfg_t pc;
            char why[192];
            memset(&pc, 0, sizeof(pc));
            pc.base    = 0x1000000ull;
            pc.n_addrs = 1;
            pc.stride  = 64;
            pc.hint4   = cfg.hint4;
            pc.mops    = 0.0;
            pc.max_ms  = DBL_CELL_MAX_MS;
            if (tgen_pressure_validate(&pc, TGEN_MODE_PRESSURE, why,
                                       sizeof(why)) != 0) {
                fprintf(stderr, "REFUSED: --host-hold needs the antagonist in "
                        "TGEN_MODE_PRESSURE and this run's shape is not "
                        "launchable: %s\n", why);
                goto out;
            }
        }
    }
    if (cfg.hit) {
        /* Every one of these is load-bearing; see the DBL_HIT_* block. */
        if ((unsigned long long)cfg.ws_bytes > DBL_HIT_WS_MAX) {
            fprintf(stderr, "REFUSED: --hit needs --ws-bytes <= %lluK so both "
                    "regions fit the 256 KiB DCOH cache; got %lld\n",
                    (unsigned long long)(DBL_HIT_WS_MAX >> 10), cfg.ws_bytes);
            goto out;
        }
        if (cfg.no_flush) {
            fprintf(stderr, "REFUSED: --hit needs the per-rep flush and so "
                    "cannot be combined with --no-flush. The flush is what "
                    "empties the HOST cache; without it a cas/op of ~0 could "
                    "equally be a device miss served from host LLC, and the "
                    "iMC counter cannot tell those apart\n");
            goto out;
        }
        if (cfg.row && cfg.row->hdm) {
            fprintf(stderr, "REFUSED: --hit is host-attached rows only. The "
                    "DCOH host-memory cache is the 256 KiB structure this "
                    "measures; HDM has its own, separate 64 KiB HDM$, and the "
                    "flush that empties the host cache does not run on HDM "
                    "rows\n");
            goto out;
        }
        /* Pre-check the antagonist's PRESSURE launch here, on the host, so a
         * bad config reads as "stride 96 is not 64-byte aligned" instead of a
         * bare TGEN_STATUS_REFUSED at launch time -- the whole point of
         * tgen_pressure_validate() being pure.  The base address is not known
         * until the buffer is allocated, so this checks everything except it
         * and passes a plausibly-aligned placeholder. */
        {
            tgen_pressure_cfg_t pc;
            char why[192];
            memset(&pc, 0, sizeof(pc));
            pc.base    = 0x1000000ull;         /* placeholder, 64 B aligned */
            pc.n_addrs = 1;                    /* the real size comes later */
            pc.stride  = 64;
            pc.hint4   = cfg.hint4;
            pc.mops    = 0.0;
            pc.max_ms  = DBL_CELL_MAX_MS;
            if (tgen_pressure_validate(&pc, TGEN_MODE_PRESSURE, why,
                                       sizeof(why)) != 0) {
                fprintf(stderr, "REFUSED: --hit needs the antagonist in "
                        "TGEN_MODE_PRESSURE and this run's shape is not "
                        "launchable: %s\n", why);
                goto out;
            }
        }
    }

    /* ---- CHA group + trace, validated BEFORE the dry-run exit ---------
     * Same rule as the interferer below: `make check` only ever reaches the
     * dry-run path, so validation after it is validation nothing runs. */
    if      (!strcmp(cfg.cha_group_s, "none"))     cfg.cha_gid = BW_PMON_NONE;
    else if (!strcmp(cfg.cha_group_s, "torq"))     cfg.cha_gid = BW_PMON_TORQ;
    else if (!strcmp(cfg.cha_group_s, "prq"))      cfg.cha_gid = BW_PMON_PRQ;
    else if (!strcmp(cfg.cha_group_s, "torq_cxl")) cfg.cha_gid = BW_PMON_TORQ_CXL;
    else if (!strcmp(cfg.cha_group_s, "prq_occ"))  cfg.cha_gid = BW_PMON_PRQ_OCC;
    else if (!strcmp(cfg.cha_group_s, "all_occ"))  cfg.cha_gid = BW_PMON_ALL_OCC;
    else if (!strncmp(cfg.cha_group_s, "prq_opc_occ:", 12)
             || !strncmp(cfg.cha_group_s, "prq_opc:", 8)
             || !strncmp(cfg.cha_group_s, "prq_opcM:", 9)
             || !strncmp(cfg.cha_group_s, "prq_opcP:", 9)) {
        int occ = cfg.cha_group_s[7] == '_';
        cfg.cha_opc_en = cfg.cha_group_s[7] == 'M' ? 0x200u
                       : cfg.cha_group_s[7] == 'P' ? 0x400u : 0x600u;
        cfg.n_cha_opc = dbl_parse_opc_list(strchr(cfg.cha_group_s, ':') + 1,
                                           cfg.cha_opc, 4);
        if (cfg.n_cha_opc < 1 || (occ && cfg.n_cha_opc != 1)) {
            fprintf(stderr, "REFUSED: --cha-group %s needs %s hex IDI opcode%s "
                    "after the colon (e.g. prq_opc:11e,102,186,18c or prq_opc_occ:102)\n",
                    cfg.cha_group_s, occ ? "exactly one" : "one to four", occ ? "" : "s");
            goto out;
        }
        cfg.cha_gid = occ ? DBL_CHA_RT_OCC : DBL_CHA_RT_INS;
    }
    else {
        fprintf(stderr, "REFUSED: unknown --cha-group %s "
                "(none | torq | prq | torq_cxl | prq_occ | all_occ | prq_opc:.. | prq_opc_occ:..)\n", cfg.cha_group_s);
        goto out;
    }

    if (cfg.trace_rates_s) {
        cfg.ntrace_rates = parse_rates(cfg.trace_rates_s, cfg.trace_rates,
                                       DBL_MAX_RATES);
        if (cfg.ntrace_rates <= 0) {
            fprintf(stderr, "REFUSED: could not parse --trace-rates '%s'\n",
                    cfg.trace_rates_s);
            goto out;
        }
        /* The trace measures MEDIA beats on the HDM AXI bus. A host-DRAM row
         * never touches that bus, so a traced cell there would capture
         * nothing and the coverage gate would fail every cell — refuse
         * plainly instead of producing a run full of invalid rows. */
        if (!cfg.row->hdm) {
            fprintf(stderr, "REFUSED: --trace-rates needs an HDM row "
                    "(--row d__hdm_hb or d__hdm_db); %s never reaches the "
                    "HDM AXI bus that the monitor taps\n", cfg.row->name);
            goto out;
        }
        if (cfg.trace_vic_mops <= 0.0 || cfg.trace_vic_mops > 1.0) {
            fprintf(stderr, "REFUSED: --trace-vic-mops %.4f outside (0, 1.0]. "
                    "The drain does ~4 MMIO round trips per beat and one read "
                    "makes two beats, so anything near 1 Mops/s overflows a "
                    "ring that cannot report it.\n", cfg.trace_vic_mops);
            goto out;
        }
        if (cfg.trace_secs <= 0.0 || cfg.trace_secs > 60.0) {
            fprintf(stderr, "REFUSED: --trace-secs outside (0, 60]\n");
            goto out;
        }
        if (cfg.trace_cap < 4096 || cfg.trace_cap > (1 << 24)) {
            fprintf(stderr, "REFUSED: --trace-cap outside [4096, 16777216]\n");
            goto out;
        }
        if (cfg.trace_window_lines < 0 || cfg.trace_window_lines > (1 << 22)) {
            fprintf(stderr, "REFUSED: --trace-window-lines outside [0, 4194304]\n");
            goto out;
        }
        /* A cyclic sweep needs the victim engine to itself: the loaded cells
         * cannot relaunch mid-trace without tripping the two-port guard, and a
         * windowed loaded cell is not a thing this measures. */
        if (cfg.trace_window_lines > 0) {
            for (int i = 0; i < cfg.ntrace_rates; i++) {
                if (cfg.trace_rates[i] != DBL_RATE_OFF) {
                    fprintf(stderr, "REFUSED: --trace-window-lines is solo-only "
                            "(--trace-rates off); a loaded traced cell cannot "
                            "relaunch the victim while its trace runs\n");
                    goto out;
                }
            }
        }
    }

    cfg.hdm_node = -1;
    (void)hdm_discover(&cfg.hdm_node);
    cfg.node = cfg.row->hdm ? cfg.hdm_node : cfg.row->node;
    if (cfg.row->hdm && cfg.hdm_node < 0) {
        fprintf(stderr, "REFUSED: --row %s needs the HDM node and "
                "hdm_discover() found none\n", cfg.row->name);
        goto out;
    }

    plat_report_kv(ctx->rep, "row", "%s", cfg.row->name);
    plat_report_kv(ctx->rep, "row_target", "%s", cfg.row->target);
    plat_report_kv_int(ctx->rep, "target_node", cfg.node);
    plat_report_kv_int(ctx->rep, "hdm_node", cfg.hdm_node);
    plat_report_kv_int(ctx->rep, "target_hdm", cfg.row->hdm);
    plat_report_kv_int(ctx->rep, "d2h_bypass", cfg.row->d2h_bypass);
    plat_report_kv_int(ctx->rep, "n_rates", cfg.nrates);
    plat_report_kv(ctx->rep, "host_hold", "%s", cfg.host_hold);
    {
        uint64_t placed = 0; int nc = 0;
        if (cfg.host_hold_on
            && bw_setup_placed_preview(cfg.host_hold, (uint64_t)cfg.ws_bytes,
                                       0, &placed, &nc) == 0) {
            plat_report_kv_int(ctx->rep, "host_hold_placed_bytes",
                               (long long)placed);
            plat_report_kv_int(ctx->rep, "host_hold_ncpus", nc);
        }
    }

    /* ---- the host interferer, validated BEFORE the dry-run exit --------
     * `make check` only reaches the dry-run path, so validation placed after
     * the early return is validation nothing ever runs. */
    cfg.interf_group = parse_interf_group(cfg.interf_group_s);
    if ((int)cfg.interf_group < 0) {
        fprintf(stderr, "REFUSED: unknown --interf-group %s\n", cfg.interf_group_s);
        goto out;
    }
    if (cfg.interf_group != HI_G_NONE) {
        cfg.nicpu = parse_cpulist(cfg.interf_cpus_s, cfg.icpu, DBL_MAX_ICPU);
        if (cfg.nicpu < 0) {
            fprintf(stderr, "REFUSED: cannot parse --interf-cpus \"%s\"\n",
                    cfg.interf_cpus_s ? cfg.interf_cpus_s : "");
            goto out;
        }
        if (cfg.nicpu < cfg.interf_threads) {
            fprintf(stderr, "REFUSED: --interf-group %s needs at least "
                    "--interf-threads (%d) cpus in --interf-cpus, got %d\n",
                    cfg.interf_group_s, cfg.interf_threads, cfg.nicpu);
            goto out;
        }
        if (cfg.interf_threads < 1) {
            fprintf(stderr, "REFUSED: --interf-threads >= 1\n");
            goto out;
        }
        if (cfg.interf_target == 0.0) {
            fprintf(stderr, "REFUSED: --interf-target 0 starts a pool and "
                    "leaves it parked -- that is a `none` cell wearing "
                    "another group's label. Use --interf-group none.\n");
            goto out;
        }
        /* Same empty-window traps home_interf_probe refuses, for the same
         * reason: an empty window makes every draw a `skipped`, and the row
         * still gets written under the group's name. */
        if (cfg.wb_blocks < 1 && (cfg.interf_group == HI_G_BEHIND_RD ||
                                  cfg.interf_group == HI_G_BEHIND_WR ||
                                  cfg.interf_group == HI_G_BEHIND_FLUSH_RD ||
                                  cfg.interf_group == HI_G_BEHIND_FLUSH_WR)) {
            fprintf(stderr, "REFUSED: --wb-blocks >= 1 for a behind_* group\n");
            goto out;
        }
        if (cfg.w_in_blocks < 1 && (cfg.interf_group == HI_G_INWIN_RD ||
                                    cfg.interf_group == HI_G_INWIN_WR ||
                                    cfg.interf_group == HI_G_INWIN_FLUSH_RD ||
                                    cfg.interf_group == HI_G_INWIN_FLUSH_WR)) {
            fprintf(stderr, "REFUSED: --w-in-blocks >= 1 for an inwin_* group\n");
            goto out;
        }
        /* REMOVED 2026-08-20: the "DIMMA1 back door" refusal.
         *
         * It refused a host interferer pool on any node-1 row, on the theory
         * that node-1 DRAM was the hazard. That theory is dead: the host
         * resets are now attributed to the DEVICE's Device Bias
         * (`d2h_bypass = 1`) implementation, not to a bad DIMM
         * (doc/opened_issues/hdm_db_nc_host_reset.md, closed 2026-08-20).
         * Node-1 DRAM is ordinary memory and a host pool on it is an ordinary
         * workload. The one refusal that stays is --row d__hdm_db, which is
         * the actual cause. */
    }
    plat_report_kv(ctx->rep, "interf_group_resolved", "%s",
                   HI_GROUP_NAMES[cfg.interf_group]);
    plat_report_kv_int(ctx->rep, "interf_ncpu", cfg.nicpu);

    if (ctx->dry_run) {
        printf("[dry-run] device_bw_lat row=%s target=%s node=%d "
               "target_hdm=%d d2h_bypass=%d\n",
               cfg.row->name, cfg.row->target, cfg.node,
               cfg.row->hdm, cfg.row->d2h_bypass);
        printf("[dry-run] hint=%s rates=%d reps=%d duration=%.2fs ws=%lld B "
               "victim_frac=%.2f max_windows=%d\n",
               cfg.hint_s, cfg.nrates, cfg.reps, cfg.duration_s,
               cfg.ws_bytes, cfg.victim_frac, cfg.max_windows);
        printf("[dry-run] window counters: BAT_CYCLES(%d) P1_%s_FIRE(%d) "
               "P0_%s_FIRE(%d)\n",
               dbl_win_idx[0],
               cfg.victim_write ? "AW" : "AR", dbl_win_idx[1],
               cfg.press_write  ? "AW" : "AR", dbl_win_idx[2]);
        printf("[dry-run] interf_group=%s cpus=%d target=%.2f GiB/s threads=%d "
               "wb=%d w_in=%d wa=%d unrel=%lld B\n",
               HI_GROUP_NAMES[cfg.interf_group], cfg.nicpu, cfg.interf_target,
               cfg.interf_threads, cfg.wb_blocks, cfg.w_in_blocks,
               cfg.wa_blocks, cfg.interf_bytes);
        printf("[dry-run] cha_group=%s trace_rates=%d vic_mops=%.4f "
               "trace_secs=%.2f cap=%d\n",
               cfg.cha_group_s, cfg.ntrace_rates, cfg.trace_vic_mops,
               cfg.trace_secs, cfg.trace_cap);
        printf("[dry-run] %d cells (%d rates x %d reps) + %d traced cells; "
               "each cell = arm + dual launch (P1 serialize, P0 open loop) + "
               "sampled shutters + STOP_BOTH.\n",
               cfg.nrates * cfg.reps, cfg.nrates, cfg.reps,
               cfg.ntrace_rates * cfg.reps);
        plat_report_csv_header(ctx->rep, DBL_CSV_HEADER);
        rc = 0;
        goto out;
    }

    /* ---- buffer ------------------------------------------------------ */
    /* 2 MiB pages under --hit: the working set is at most 192 KiB, and
     * asking for it with BW_HP_1G would round the request up to a whole 1 GiB
     * hugepage and consume one from a pool that has two. */
    buf = bw_alloc((size_t)cfg.ws_bytes, cfg.node,
                   cfg.hit ? BW_HP_2M : BW_HP_1G);
    if (!buf) {
        fprintf(stderr, "[fatal] bw_alloc(%lld B, node %d) failed\n",
                cfg.ws_bytes, cfg.node);
        goto out;
    }
    bw_buf_describe(buf, cfg.row->name);

    /* The generator walks base + i*stride in PA space and does not wrap, so a
     * cell may never be longer than ONE physically-contiguous chunk. chunks[0]
     * is the only region this program uses; a fragmented buffer is refused
     * rather than silently measured over a shorter walk. */
    if (buf->nchunks < 1 || buf->chunks[0].bytes < (size_t)cfg.ws_bytes) {
        fprintf(stderr, "REFUSED: need %lld B of CONTIGUOUS PA, got %zu B in "
                "chunk 0 (%d chunks, page size %zu). Reserve 1 GiB hugepages:\n"
                "  echo N | sudo tee /sys/devices/system/node/node%d/hugepages/"
                "hugepages-1048576kB/nr_hugepages\n",
                cfg.ws_bytes, buf->nchunks ? buf->chunks[0].bytes : 0,
                buf->nchunks, buf->hp_bytes, cfg.node);
        goto out;
    }

    /* THE wedge gate: target_hdm is derived from where the buffer demonstrably
     * IS, never from the row table alone. */
    {
        int within = (cfg.hdm_node >= 0)
                   ? bw_buf_pa_within_node(buf, cfg.hdm_node) : 0;
        int outside = (cfg.hdm_node >= 0)
                    ? bw_buf_pa_outside_node(buf, cfg.hdm_node) : 1;
        if (cfg.row->hdm && within != 1) {
            fprintf(stderr, "REFUSED: --row %s but the buffer is not provably "
                    "inside HDM node %d (within=%d)\n",
                    cfg.row->name, cfg.hdm_node, within);
            goto out;
        }
        if (!cfg.row->hdm && outside != 1) {
            fprintf(stderr, "REFUSED: --row %s but the buffer overlaps HDM "
                    "node %d (outside=%d)\n",
                    cfg.row->name, cfg.hdm_node, outside);
            goto out;
        }
        plat_report_kv_int(ctx->rep, "pa_within_hdm", within);
        plat_report_kv_int(ctx->rep, "pa_outside_hdm", outside);
    }

    /* Size the two regions from the REQUESTED working set, not from the
     * allocation.  bw_alloc rounds up to a whole page, so a 128 KiB request
     * on 2 MiB pages returns 2 MiB; taking the regions from that would make
     * --hit's carefully-capped working set 16x too large and put it straight
     * back outside the DCOH.  For every run before --hit existed the two are
     * equal (1 GiB requested, 1 GiB page), so this changes no earlier
     * measurement. */
    uint64_t ws_lines = (uint64_t)cfg.ws_bytes / 64u;
    if (cfg.l2f) {
        /* path1 v3 sizes the two regions by ROLE, not by a fraction: port 0
         * needs an active set small enough to stay in the re-dirty cores' L2
         * (--press-bytes, 8 MiB) and port 1 needs everything else.  Both come
         * out of the SAME contiguous chunk on purpose -- the generator walks
         * PA linearly and a second allocation would have to be proven
         * contiguous on its own, which 2 MiB pages do not give. */
        antag_lines  = (uint64_t)cfg.press_bytes / 64u;
        victim_lines = ws_lines - antag_lines;
    } else {
        victim_lines = (uint64_t)((double)ws_lines * cfg.victim_frac);
        antag_lines  = ws_lines - victim_lines;
    }
    antag_pa     = buf->chunks[0].phys;
    victim_pa    = antag_pa + antag_lines * 64u;

    plat_report_kv(ctx->rep, "buf_phys", "0x%016" PRIx64, buf->chunks[0].phys);
    plat_report_kv_int(ctx->rep, "buf_chunk0_bytes", (long long)buf->chunks[0].bytes);
    plat_report_kv_int(ctx->rep, "buf_hp_bytes", (long long)buf->hp_bytes);
    plat_report_kv_int(ctx->rep, "antag_lines", (long long)antag_lines);
    plat_report_kv_int(ctx->rep, "victim_lines", (long long)victim_lines);
    printf("[buf] antagonist PA 0x%016" PRIx64 " %" PRIu64 " lines | "
           "victim PA 0x%016" PRIx64 " %" PRIu64 " lines\n",
           antag_pa, antag_lines, victim_pa, victim_lines);

    /* ---- the polling thread's own placement (path1 v3, ds §2) ---------- *
     * THIS thread is the one that reads BSTAT and publishes the victim's
     * cursor, and it must not sit on the holder socket: v2 measured the curve
     * rising 5 ns when it landed on the probe's core (path1 log.md §7).  Pin
     * and ramp it -- an 800 MHz poller lengthens the MMIO round trip and so
     * the cursor's lag. */
    if (cfg.l2f) {
        plat_cpu_freq_pin(cfg.poll_cpu);
        if (plat_cpu_pin_and_ramp(cfg.poll_cpu) == 0)
            fprintf(stderr, "[warn] could not pin the polling thread to cpu "
                    "%d -- the cursor's lag and the MMIO cadence are then "
                    "whatever the scheduler decides\n", cfg.poll_cpu);
        plat_report_kv_int(ctx->rep, "poll_cpu", cfg.poll_cpu);
    }

    /* ---- device ------------------------------------------------------ */
    if (tgen_open(&h, cfg.bdf) != 0) {
        fprintf(stderr, "[fatal] tgen_open(%s) failed\n", cfg.bdf);
        goto out;
    }
    opened = 1;

    if (cfg.row->hdm) {
        if (hdm_smoke(&h, antag_pa, cfg.row->d2h_bypass, cfg.hint4) != 0) goto out;
        if (hdm_smoke(&h, victim_pa, cfg.row->d2h_bypass, cfg.hint4) != 0) goto out;
    }
    if (cfg.hdm_smoke) { rc = 0; goto out; }

    if (cfg.pin_uncore) {
        /* BOTH sockets (the argument is a socket COUNT, not an id). A slow
         * uncore backpressures the CXL IP's AR channel and the device honestly
         * reports being refused — that artifact reads 318 Mops/s with 56 %
         * ar_stall where the pinned machine reads 398 with zero, and it is the
         * single easiest way to publish a host limit as a device one
         * (dualport_bw README, blind spot 1). The remote socket matters here
         * because one row homes its memory there. */
        cha = plat_cha_open(2);
        if (cha) plat_cha_uncore_pin(cha, 0x17);
        else fprintf(stderr, "[warn] plat_cha_open failed; uncore NOT pinned — "
                     "ar_stall on this run says as much about the host as the "
                     "device\n");
        plat_report_kv_bool(ctx->rep, "uncore_pinned", cha != NULL);
    }
    if (!cfg.row->hdm) imc = bw_imc_open(cfg.node == 0 ? 0 : 1);
    plat_report_kv_bool(ctx->rep, "imc_witness", imc != NULL);

    /* ---- CHA PMON sampler --------------------------------------------
     * BOTH sockets: the device sits on socket 1 but one row homes its memory
     * on socket 0, and the PRQ queue that carries CXL.cache lives at whichever
     * CHA owns the address. The interval is longer than the whole run so the
     * background thread never ticks — read_now is the only accessor, and it
     * is what makes a 40-215 ms cell measurable without the sampler's own
     * ~27 k syscalls/s landing inside the window. */
    if (cfg.cha_gid != BW_PMON_NONE) {
        plat_cha_sampler_cfg_t sc;
        memset(&sc, 0, sizeof(sc));
        sc.core_s0 = 0;
        sc.core_s1 = 32;
        sc.interval_ms = 3600000;
        const plat_cha_sampler_evt_t *ev;
        const char *nm[4];
        if (cfg.cha_gid == DBL_CHA_RT_INS || cfg.cha_gid == DBL_CHA_RT_OCC) {
            /* Opcode-filtered PRQ_NON_IOSF pairs (ds s13).  xtra = NOFILT |
             * OPC(opc): the same composition plat_msr.h uses for IA_DRD.
             * Occupancy stays in slot 0 (counter-0-only event). */
            for (int i = 0; i < 4; i++) {
                plat_cha_sampler_evt_t *e = &g_cha_rt_evt[i];
                unsigned opc = cfg.cha_opc[i < cfg.n_cha_opc ? i : 0];
                e->event = CHA_EV_TOR_INSERTS; e->umask = TOR_UMASK_PRQ_NON_IOSF;
                e->umask_ext = (uint64_t)(TOR_XTRA_NOFILT | cfg.cha_opc_en
                                          | ((unsigned long long)opc << 11)) << TOR_XTRA_SHIFT;
                snprintf(g_cha_rt_name[i], sizeof g_cha_rt_name[i],
                         "TOR_INSERTS.PRQ_NON_IOSF.opc%03x", opc);
                if (cfg.cha_gid == DBL_CHA_RT_INS && i >= cfg.n_cha_opc) {
                    e->umask_ext = (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT;
                    snprintf(g_cha_rt_name[i], sizeof g_cha_rt_name[i],
                             "TOR_INSERTS.PRQ_NON_IOSF");
                }
            }
            if (cfg.cha_gid == DBL_CHA_RT_OCC) {
                g_cha_rt_evt[0].event = CHA_EV_TOR_OCCUPANCY;
                snprintf(g_cha_rt_name[0], sizeof g_cha_rt_name[0],
                         "TOR_OCCUPANCY.PRQ_NON_IOSF.opc%03x", cfg.cha_opc[0]);
                g_cha_rt_evt[2].umask_ext = (uint64_t)TOR_XTRA_NOFILT << TOR_XTRA_SHIFT;
                snprintf(g_cha_rt_name[2], sizeof g_cha_rt_name[2], "TOR_INSERTS.PRQ_NON_IOSF");
                g_cha_rt_evt[3].event = CHA_EV_RxC_INSERTS; g_cha_rt_evt[3].umask = 0x20;
                g_cha_rt_evt[3].umask_ext = 0;
                snprintf(g_cha_rt_name[3], sizeof g_cha_rt_name[3], "RxC_INSERTS.PRQ_REJ");
            }
            for (int i = 0; i < 4; i++) { g_cha_rt_evt[i].name = g_cha_rt_name[i]; nm[i] = g_cha_rt_name[i]; }
            ev = g_cha_rt_evt;
        } else {
            ev = (const plat_cha_sampler_evt_t *)BW_PMON_GROUPS[cfg.cha_gid];
            for (int i = 0; i < 4; i++) nm[i] = bw_pmon_slot_name(cfg.cha_gid, i);
        }
        cha_smp = plat_cha_sampler_start_ex(&sc, ev,
                                            PLAT_CHA_SAMPLER_MAX_EVENTS);
        if (!cha_smp)
            fprintf(stderr, "[warn] cha sampler failed — cha_* columns empty\n");
        else
            printf("[cha] group %s: %s / %s / %s / %s\n", cfg.cha_group_s,
                   nm[0], nm[1], nm[2], nm[3]);
    }
    plat_report_kv(ctx->rep, "cha_group", "%s", cfg.cha_group_s);
    plat_report_kv_bool(ctx->rep, "cha_sampler", cha_smp != NULL);

    /* ---- the media trace ---------------------------------------------
     * Opened before the buffer is walked so the PA -> device-offset solve can
     * run once, up front, against a quiet device. Everything downstream needs
     * that mapping: the filter window is expressed in device-offset space and
     * no register reports the offset. */
    if (cfg.ntrace_rates > 0) {
        hdm_drain_cfg_t dc;
        memset(&dc, 0, sizeof(dc));
        dc.bdf     = cfg.bdf;
        dc.cap_max = (unsigned)cfg.trace_cap;
        drain = hdm_drain_start(&dc);
        if (!drain) {
            fprintf(stderr, "[fatal] hdm_drain_start(%s) failed: %s\n",
                    cfg.bdf, strerror(errno));
            goto out;
        }
        if (calibrate_offset(&h, &cfg, drain, victim_pa, victim_lines,
                             &delta_lines) != 0) {
            fprintf(stderr, "[fatal] the traced cells cannot be windowed "
                    "without the PA->device-offset mapping\n");
            goto out;
        }
        have_delta = 1;
        plat_report_kv_int(ctx->rep, "hdm_offset_delta_lines",
                           (long long)delta_lines);
        plat_report_kv_int(ctx->rep, "trace_cap_beats", cfg.trace_cap);
        plat_report_kv(ctx->rep, "trace_vic_mops", "%.4f", cfg.trace_vic_mops);
    }

    wins = calloc((size_t)cfg.max_windows, sizeof(*wins));
    if (!wins) { fprintf(stderr, "[fatal] out of memory\n"); goto out; }

    /* ---- the host interferer ------------------------------------------
     * Started ONCE, outside the rep loop, and released once. A cell here is
     * 40-215 ms while hi_interf_start() ramps every worker's core clock,
     * which costs seconds -- starting per cell would make the pool's setup
     * the whole run. Per-cell accounting comes from snapshot deltas instead.
     *
     * It runs during the per-rep clflush sweep too. That is deliberate and
     * harmless: the sweep exists to drop host copies before a rep, and every
     * paced interferer iteration flushes its own line anyway. */
    if (cfg.interf_group != HI_G_NONE) {
        hi_interf_cfg_t ipc;
        uint64_t ipc_extent_lines = 0;
        char *vic_va = (char *)buf->chunks[0].virt + antag_lines * 64u;

        g_vic_blocks = victim_lines / HI_LINES_PER_BLOCK;
        /* --host-hold makes the victim region HOST-CACHE-sized, which at the
         * L1 rung is under one 2 MiB window block, so the block-quantised
         * picker has nothing to aim at.  It also makes the sliding window the
         * wrong construction: the three levels of one panel have to mean the
         * same thing, and a window that slides at 24 MiB but degenerates to
         * "the whole region" at 768 KiB does not.  So under --host-hold the
         * inwin_* groups draw UNIFORMLY over the victim's whole region at
         * every level -- the same construction host_bw_lat_probe's ring_*
         * groups use, and for the same reason. */
        if (cfg.host_hold_on) {
            ipc_extent_lines = victim_lines;
        } else if (g_vic_blocks == 0) {
            fprintf(stderr, "REFUSED: victim region is %llu lines, under one "
                    "%llu-line block -- no window to aim at\n",
                    (unsigned long long)victim_lines,
                    (unsigned long long)HI_LINES_PER_BLOCK);
            goto out;
        }
        /* The unrel_* arena is a SEPARATE allocation on the row's own node:
         * same home, same medium, addresses the device never touches. Carving
         * it out of the device buffer instead would put it inside the
         * antagonist's walk and move the x axis. */
        ibuf = bw_alloc((size_t)cfg.interf_bytes, cfg.node, BW_HP_2M);
        if (!ibuf) {
            fprintf(stderr, "[fatal] bw_alloc(%lld B, node %d) for the "
                    "interferer arena failed\n", cfg.interf_bytes, cfg.node);
            goto out;
        }
        bw_buf_describe(ibuf, "interf-unrel");

        hi_flush_init();
        /* Arm the restore path BEFORE the first system-wide side effect: both
         * the cpufreq pin and MSR 0x1a4 outlive this process. */
        atexit(dbl_restore);
        signal(SIGINT, dbl_restore_sig);
        signal(SIGTERM, dbl_restore_sig);
        for (int i = 0; i < cfg.nicpu; i++) plat_cpu_freq_pin(cfg.icpu[i]);
        dbl_prefetch_disable(cfg.icpu, cfg.nicpu);
        plat_report_kv_int(ctx->rep, "interf_prefetch_disabled_cpus", g_pf_n);

        memset(&ipc, 0, sizeof(ipc));
        ipc.group         = cfg.interf_group;
        ipc.nthreads      = cfg.interf_threads;
        ipc.cpus          = cfg.icpu;          /* static storage, outlives it */
        ipc.unrel_base    = (char *)ibuf->chunks[0].virt;
        ipc.unrel_lines   = (uint64_t)cfg.interf_bytes / 64u;
        ipc.extent_base   = vic_va;
        ipc.extent_blocks = g_vic_blocks;
        ipc.wb_blocks     = (uint64_t)cfg.wb_blocks;
        ipc.wa_blocks     = (uint64_t)cfg.wa_blocks;
        ipc.w_in_blocks   = (uint64_t)cfg.w_in_blocks;
        ipc.extent_lines  = ipc_extent_lines;   /* 0 unless --host-hold */
        ipc.cur_block     = &g_vic_cur_block;
        ipc.pin_freq      = 1;
        if (hi_interf_start(&ipool, &ipc) != 0) {
            fprintf(stderr, "[fatal] hi_interf_start failed\n");
            goto out;
        }
        have_pool = 1;
        printf("[interf] %s on %d cpus, %.2f GiB/s, victim region %llu blocks "
               "(wb=%d w_in=%d wa=%d), unrel arena %lld B on node %d\n",
               HI_GROUP_NAMES[cfg.interf_group], cfg.interf_threads,
               cfg.interf_target, (unsigned long long)g_vic_blocks,
               cfg.wb_blocks, cfg.w_in_blocks, cfg.wa_blocks,
               cfg.interf_bytes, cfg.node);
    }

    /* ---- the path1 v3 pools (ds §3.1, §3.5) ---------------------------- *
     * Both started ONCE, outside the rep loop, for the same reason the
     * interferer is: hi_interf_start ramps every worker's core clock, which
     * costs seconds, against a 40-215 ms cell.  Per-cell accounting comes
     * from snapshot deltas; per-cell RELEASE is still required for the holder
     * pool, because hi_ahead_fn sweeps the extent exactly once per go edge. */
    if (cfg.l2f) {
        hi_interf_cfg_t hpc;
        char *vic_va = (char *)buf->chunks[0].virt + antag_lines * 64u;

        g_vic_blocks = victim_lines / HI_LINES_PER_BLOCK;
        if (g_vic_blocks == 0) {
            fprintf(stderr, "REFUSED: victim region is %llu lines, under one "
                    "%llu-line block -- the holder pool has nothing to sweep\n",
                    (unsigned long long)victim_lines,
                    (unsigned long long)HI_LINES_PER_BLOCK);
            goto out;
        }

        hi_flush_init();
        atexit(dbl_restore);
        signal(SIGINT, dbl_restore_sig);
        signal(SIGTERM, dbl_restore_sig);
        for (int i = 0; i < cfg.nhcpu; i++) plat_cpu_freq_pin(cfg.hcpu[i]);
        for (int i = 0; i < cfg.nrcpu; i++) plat_cpu_freq_pin(cfg.rcpu[i]);
        /* CLAUDE.md's prefetch rule: a prefetch-assisted holder fetches past
         * its stripe and a prefetch-assisted re-dirty core pulls in lines it
         * is not about to write. */
        dbl_prefetch_disable(cfg.hcpu, cfg.nhcpu);
        dbl_prefetch_disable(cfg.rcpu, cfg.nrcpu);

        memset(&hpc, 0, sizeof(hpc));
        hpc.group         = HI_G_AHEAD_WR;    /* write: the line must end M  */
        hpc.nthreads      = cfg.nhcpu;
        hpc.cpus          = cfg.hcpu;
        hpc.extent_base   = vic_va;
        hpc.extent_blocks = g_vic_blocks;
        hpc.wa_blocks     = (uint64_t)cfg.wa_blocks;
        hpc.cur_block     = &g_vic_cur_block;
        hpc.pin_freq      = 1;
        hpc.sweep_all     = 1;                /* every holder is another L2  */
        if (hi_interf_start(&hpool, &hpc) != 0) {
            fprintf(stderr, "[fatal] the holder pool failed to start\n");
            goto out;
        }
        have_hold = 1;

        /* The re-dirty pool: one contiguous slice of PORT 0's active set per
         * core.  A remainder would leave the tail of the set held by nobody,
         * so the last core takes it. */
        rdw = calloc((size_t)cfg.nrcpu, sizeof(*rdw));
        if (!rdw) { fprintf(stderr, "[fatal] out of memory\n"); goto out; }
        {
            uint64_t total = (uint64_t)cfg.press_bytes;
            uint64_t per   = (total / (uint64_t)cfg.nrcpu) & ~(HI_LINE - 1);
            for (int i = 0; i < cfg.nrcpu; i++) {
                rdw[i].ctl    = &rdctl;
                rdw[i].slice  = (char *)buf->chunks[0].virt + i * per;
                rdw[i].bytes  = (i == cfg.nrcpu - 1) ? total - i * per : per;
                rdw[i].cpu    = cfg.rcpu[i];
                rdw[i].parked = 1;
            }
            for (int i = 0; i < cfg.nrcpu; i++) {
                if (pthread_create(&rdw[i].thr, NULL, dbl_redirty_fn,
                                   &rdw[i]) != 0) {
                    fprintf(stderr, "[fatal] re-dirty pthread_create failed\n");
                    goto out;
                }
                nrdw++;
            }
            for (int i = 0; i < nrdw; i++) {
                for (int k = 0; k < 3000 && !rdw[i].ready; k++) usleep(10000);
                if (!rdw[i].ready || rdw[i].pin_err) {
                    fprintf(stderr, "[fatal] re-dirty worker could not pin to "
                            "cpu %d\n", rdw[i].cpu);
                    goto out;
                }
            }
            printf("[l2f] %d holders (%.1f KiB pending each, Wa=%d) over %llu "
                   "victim blocks; %d re-dirty cores over %lld B of port-0 "
                   "active set (%.0f KiB each); poll cpu %d\n",
                   cfg.nhcpu, cfg.holder_share_kib, cfg.wa_blocks,
                   (unsigned long long)g_vic_blocks, nrdw, cfg.press_bytes,
                   (double)per / 1024.0, cfg.poll_cpu);
        }
        plat_report_kv(ctx->rep, "holder_cpus", "%s", cfg.holder_cpus_s);
        plat_report_kv(ctx->rep, "redirty_cpus", "%s", cfg.redirty_cpus_s);
        plat_report_kv_int(ctx->rep, "holder_threads", cfg.nhcpu);
        plat_report_kv_int(ctx->rep, "redirty_threads", nrdw);
        plat_report_kv_dbl(ctx->rep, "holder_share_kib", cfg.holder_share_kib);
        plat_report_kv_int(ctx->rep, "press_bytes", cfg.press_bytes);
    }
    plat_report_kv_int(ctx->rep, "l2f_row", cfg.l2f);

    plat_report_csv_header(ctx->rep, DBL_CSV_HEADER);

    for (rep = 0; rep < cfg.reps; rep++) {
        if (!cfg.no_flush && !cfg.row->hdm) {
            /* Drop host copies so a cell starts with the lines in DRAM, not in
             * the 60 MiB socket LLC. Without this the first cells of a rep
             * measure "device reads host L3" and the iMC gate catches it — but
             * catching it is not as good as not doing it. */
            size_t i;
            /* Under --host-hold the allocation is a whole 1 GiB hugepage but
             * only the first ws_bytes is ever used, and flushing the other
             * ~1000 MiB is 16 M pointless clflushes per rep.  Flush what the
             * run touches. */
            size_t flush_b = cfg.host_hold_on
                           ? (size_t)cfg.ws_bytes : buf->chunks[0].bytes;
            for (i = 0; i < flush_b; i += 64)
                _mm_clflush((char *)buf->chunks[0].virt + i);
            _mm_mfence();
        }

        for (ri = 0; ri < cfg.nrates; ri++) {
            dbl_cell_t c;
            double rate = cfg.rates[ri];

            double i_gib = 0.0, t_i0 = 0.0, t_i1 = 0.0;
            double warm_p50 = 0.0;
            uint64_t i_skip = 0, i_over = 0;
            bw_holder_t *holder = NULL;

            /* --host-hold: RE-ESTABLISH the host placement before every cell,
             * and before the interferer is released on top of it.
             *
             * Per cell and not per rep, for the same reason --hit flushes per
             * cell: the previous cell's device stream, and any interferer that
             * ran during it, both move lines out of the holder's cache.  A
             * placement established once at the top of a rep would decay
             * monotonically down the rate ladder and the curve would show the
             * decay, not the load.  bw_setup_state() also leaves the holder
             * cores SPINNING on a register-only chain rather than joining them
             * -- an idle core drops to 800 MHz within milliseconds and then
             * answers snoops at DRAM-class latency, which silently stops the
             * corner from measuring a cache forward at all. */
            if (cfg.host_hold_on) {
                if (bw_setup_state(&h, buf, cfg.host_hold, cfg.hint4,
                                   (uint64_t)cfg.ws_bytes, 0, &holder) != 0) {
                    fprintf(stderr, "[cell %d] rep %d rate %.1f: --host-hold "
                            "'%s' failed to place\n",
                            cell_no, rep, rate, cfg.host_hold);
                }
            }

            /* PER-CELL release/park, not once per run.
             *
             * Two reasons, and the second one is a correctness bug if you get
             * it wrong. (1) hi_ahead_fn() sweeps the extent EXACTLY ONCE per
             * `go` edge and then idles until go drops -- a pool released once
             * for the whole run would interfere in cell 0 and do nothing in
             * cells 1..N, silently. (2) hi_interf_release() ZEROES the
             * counters, so a snapshot taken before the release cannot be
             * differenced against one taken after it.
             *
             * The settle is also the ahead group's head start: the victim's
             * cursor is 0 at this point, so the sweeper fills blocks 1..Wa
             * before the device is launched -- the same pre-fill
             * home_interf_probe buys with its 100 ms sleep. */
            /* REPUBLISH THE CURSOR BEFORE ANY POOL IS RELEASED.
             *
             * run_cell() also sets it to 0, but it does that just before the
             * LAUNCH -- after the settle -- and by then the pools have already
             * been running against the PREVIOUS cell's end-of-walk value.  For
             * a paced interferer that is 20 ms of aiming at the wrong window.
             * For the holder pool it is fatal: hi_ahead_admit() returns
             * "overrun" for every block at or below the stale cursor, so the
             * sweeper burns blocks 1..N as overruns in the first milliseconds
             * and then works on blocks the victim will never reach in this
             * cell -- leaving exactly the blocks the victim DOES read unheld.
             *
             * Measured 2026-08-20, ds §7 step 6, before this line existed: the
             * first cell of each repetition (stale cursor ~1 block, because
             * the unpaced cell before it is slow) read 347.9-354.2 ns, while
             * every later cell (stale cursor ~17 blocks) read 367-409 ns
             * against a 413 ns cold-DRAM control -- i.e. barely held at all.
             * The gate caught it as `holder pool overran 320-360 block(s)`,
             * summed over 20 sweepers. */
            atomic_store_explicit(&g_vic_cur_block, 0, memory_order_release);
            /* The HOLDER pool has to be released per cell whatever else
             * happens: hi_ahead_fn sweeps its extent exactly ONCE per go
             * edge, so a pool released once for the whole run would hold the
             * lines for cell 0 and nothing after it, silently. */
            if (have_hold) {
                hi_interf_release(&hpool, -2.0);   /* slaved, no rate */
                hi_interf_snap(&hpool, &hc0);
            }
            /* The re-dirty pool follows PORT 0: with no antagonist there is
             * nothing to re-dirty, and "off" has to mean the pressure is off
             * rather than eight cores quietly working.  It costs nothing when
             * running (the slices are L2-resident) but this keeps the
             * zero-load anchor a true anchor, which is what the ds §5 G6
             * iMC witness is read on. */
            if (nrdw > 0) {
                if (rate != DBL_RATE_OFF) {
                    rdctl.go = 1;
                    for (int i = 0; i < nrdw; i++) rdw[i].lines = 0;
                } else {
                    dbl_redirty_park(&rdctl, rdw, nrdw);
                }
            }
            if (have_pool) {
                hi_interf_release(&ipool, cfg.interf_target);
                usleep(DBL_INTERF_SETTLE_US);
                hi_interf_snap(&ipool, &ic0);
                t_i0 = now_ms();
            }
            /* Same head start the interferer's settle buys: the sweeper fills
             * blocks 1..Wa while the victim's cursor is still 0, so port 1's
             * first read already lands on a held line. */
            if (have_hold && !have_pool) usleep(DBL_INTERF_SETTLE_US);
            /* --hit: flush, then one WARM pass, discarded, so the measured
             * pass finds the lines in the DCOH.
             *
             * The flush is PER CELL here, not per rep.  The per-rep sweep
             * above runs once before the rate ladder, so from cell 1 onward
             * the working set is already resident from the previous cell and
             * the "warm" pass is itself a hit -- which makes the ratio gate
             * compare a hit against a hit and reject a perfectly good cell.
             * Measured on hardware before this existed: cell 2 read
             * "measured 116 ns vs warm(miss) 125 ns = 0.93".  A 192 KiB
             * sweep is 3072 clflushes and costs nothing.  It has to sit AFTER the per-rep flush
             * (which emptied both caches) and BEFORE the measured cell, and
             * nothing between the two may touch the buffer from the host --
             * that ordering is the whole reason a cas/op of ~0 in the
             * measured cell can be read as a DCOH hit rather than a host-LLC
             * hit.  Its result is thrown away, including its validity: a warm
             * pass is expected to MISS on every line, which is exactly what
             * the inverted gate rejects. */
            if (cfg.hit) {
                dbl_cell_t warm;
                /* The warm pass is a SEPARATE distribution on the same cell.
                 * Without its own label the two land in raw_data/samples.txt
                 * as consecutive anonymous records and nothing says which is
                 * the flushed one. */
                plat_samples_label("row=%s rep=%d cell=%d rate=%.1f pass=warm",
                                   cfg.row_name, rep, cell_no, rate);
                {
                    size_t i;
                    for (i = 0; i < (size_t)cfg.ws_bytes; i += 64)
                        _mm_clflush((char *)buf->chunks[0].virt + i);
                    _mm_mfence();
                }
                if (run_cell(&h, &cfg, antag_pa, antag_lines,
                             victim_pa, victim_lines, rate, imc, wins,
                             &warm) != 0)
                    fprintf(stderr, "[cell %d] rep %d rate %.1f WARM pass "
                            "failed: %s\n", cell_no, rep, rate, warm.why);
                else
                    warm_p50 = warm.lat_p50;
            }
            dbl_cha_t cha0, cha1;
            cha_read(cha_smp, &cha0);
            plat_samples_label("row=%s rep=%d cell=%d rate=%.1f pass=measured",
                               cfg.row_name, rep, cell_no, rate);
            /* JUDGE LAST, NOT HERE.  judge_cell() reads hold_covered,
             * hold_overruns and imc_cas_rd_per_swept, and all three are filled
             * from the pool snapshots BELOW -- so judging here left the path1
             * v3 gates reading zeroes and passing everything.  Caught by the
             * ds §7 step 5 smoke on 2026-08-20, which reported
             * imc_cas_rd_per_swept = 1.698 against a 1.6 threshold and still
             * printed `ok`.  The CSV was always right (emit_row runs after the
             * snapshots); only the verdict was wrong. */
            int cell_ok = 0;
            if (run_cell(&h, &cfg, antag_pa, antag_lines,
                         victim_pa, victim_lines, rate, imc, wins, &c) != 0) {
                fprintf(stderr, "[cell %d] rep %d rate %.1f FAILED: %s\n",
                        cell_no, rep, rate, c.why);
            } else {
                c.warm_lat_p50 = warm_p50;
                cell_ok = 1;
            }
            /* SELF-CALIBRATION (ds 2026-08-21 §2.3).  The `off` cell of this
             * row IS the unloaded probe rate the `shared` pacing is derived
             * from, so take it from the measurement rather than from a
             * constant.  Written back into cfg, which every later cell of this
             * run reads.  An explicit --probe-mops wins and is not overwritten
             * -- that is how a run reproduces an earlier one's pacing. */
            if (cell_ok && cfg.gdir && cfg.press_shared
                && rate == DBL_RATE_OFF && cfg.probe_mops <= 0.0
                && c.achieved_mops > 0.0) {
                cfg.probe_mops = c.achieved_mops;
                plat_report_kv(ctx->rep, "probe_mops_calibrated", "%.4f",
                               cfg.probe_mops);
                printf("[gdir] probe_mops calibrated from the off cell: "
                       "%.4f Mops/s\n", cfg.probe_mops);
            }
            cha_read(cha_smp, &cha1);
            cha_delta(&cha0, &cha1, &c);
            /* The holder outlives the measured window and is stopped only
             * here, so its (zero-traffic) register spin cancels out of
             * anything the cell bracketed. */
            if (holder) { bw_holder_stop(holder); holder = NULL; }
            /* The interferer's OWN achieved rate over this cell. It is the
             * witness that the commanded GiB/s actually landed -- a pool that
             * quietly under-delivers would otherwise look like "interference
             * did nothing". Paced groups meter iters; the slaved ahead_*
             * sweeper meters covered lines instead. */
            if (have_hold) {
                hi_interf_snap(&hpool, &hc1);
                hi_interf_park(&hpool);
                c.hold_covered = hc1.covered_lines - hc0.covered_lines;
                c.hold_over    = hc1.overruns      - hc0.overruns;
                c.hold_done    = hc1.done_block;
                if (c.hold_covered)
                    c.imc_cas_rd_per_swept = (double)c.imc_cas_rd
                                           / (double)c.hold_covered;
            }
            if (nrdw > 0 && rate != DBL_RATE_OFF)
                c.redirty_lines = dbl_redirty_lines(rdw, nrdw);
            if (have_pool) {
                t_i1 = now_ms();
                hi_interf_snap(&ipool, &ic1);
                hi_interf_park(&ipool);
                uint64_t lines = (cfg.interf_group == HI_G_AHEAD_RD ||
                                  cfg.interf_group == HI_G_AHEAD_WR)
                               ? (ic1.covered_lines - ic0.covered_lines)
                               : (ic1.iters - ic0.iters);
                i_skip = ic1.skipped  - ic0.skipped;
                i_over = ic1.overruns - ic0.overruns;
                /* The pool's OWN interval, not the sampled cell window: it
                 * also runs through the launch and the drain, so dividing by
                 * cell_ms would overstate the delivered rate. */
                if (t_i1 > t_i0)
                    i_gib = (double)lines * (double)HI_LINE
                          / ((t_i1 - t_i0) / 1e3) / (double)(1ULL << 30);
            }

            /* Every input the gates read is in place now. */
            if (cell_ok) judge_cell(&cfg, &c);
            /* THE LEAD GATE (ds 2026-08-21 §4 G2), AFTER judge_cell BECAUSE
             * judge_cell WRITES c.valid.  Put before it, this verdict was
             * silently overwritten and every inverted-lead cell of the
             * 2026-08-21 device smoke reported valid=1 with a negative
             * press_lead_min sitting in the same row.
             *
             * Port 0 must stay AHEAD of port 1 for the whole cell.  If it fell
             * behind, its touches landed on lines the probe had ALREADY read,
             * which is a different experiment (and one `behind` already
             * answered).  Recorded invalid with the two lead columns saying by
             * how much, not dropped: how far the lead drifts is itself the
             * measurement that sizes the next cell. */
            if (cell_ok && c.press_k > 0 && c.press_lead_min < 0) {
                c.valid = 0;
                snprintf(c.why, sizeof(c.why),
                         "press lead went to %lld B: port 0 fell behind port 1",
                         c.press_lead_min);
            }

            emit_row(ctx, &cfg, rep, cell_no, rate, &c, i_gib, i_skip, i_over);
            printf("[cell %3d] rep %d rate %6.1f -> %7.3f GB/s  p50 %7.1f ns  "
                   "p95 %7.1f ns  little %7.1f  win %d/%d  ibw %5.2f  %s%s\n",
                   cell_no, rep, rate, c.bw_total_gb_s, c.lat_p50, c.lat_p95,
                   c.lat_little, c.win_kept, c.win_total, i_gib,
                   c.valid ? "ok" : "INVALID: ", c.valid ? "" : c.why);
            fflush(stdout);
            cell_no++;
        }

        /* ---- the traced pass ------------------------------------------
         * Its own loop, after the ladder, and NOT interleaved with it: a
         * traced cell reprograms the HDM filter and drives the global run
         * control, and doing that between two ladder cells would put a
         * different device configuration inside the curve the ladder is
         * measuring. The interferer stays parked here for the same reason —
         * this pass is about the device's own path. */
        for (ri = 0; have_delta && ri < cfg.ntrace_rates; ri++) {
            dbl_cell_t c;
            double rate = cfg.trace_rates[ri];
            dbl_cha_t cha0, cha1;

            cha_read(cha_smp, &cha0);
            if (run_traced_cell(&h, &cfg, drain, antag_pa, antag_lines,
                                victim_pa, victim_lines, delta_lines,
                                rate, &c) != 0) {
                fprintf(stderr, "[trace %d] rep %d rate %.1f FAILED: %s\n",
                        cell_no, rep, rate, c.why);
            }
            cha_read(cha_smp, &cha1);
            cha_delta(&cha0, &cha1, &c);

            {
                char tname[64];
                snprintf(tname, sizeof(tname), "trace_cell%d.csv", cell_no);
                FILE *tf = plat_report_raw(ctx->rep, tname);
                if (tf) {
                    unsigned nb = hdm_drain_capture_dump(drain, tf);
                    /* NO fclose: plat_report_raw caches the stream in the
                     * report and closes it at exp_finish, so closing it here
                     * frees it twice — which aborted the first hardware run
                     * AFTER the cell had been measured, losing the whole
                     * result.csv to an unflushed buffer. Flush instead, so a
                     * host reset cannot eat the trace either. */
                    fflush(tf);
                    printf("[trace %3d] %u beats -> raw/trace_cell%d.csv\n",
                           cell_no, nb, cell_no);
                }
            }

            emit_row(ctx, &cfg, rep, cell_no, rate, &c, 0.0, 0, 0);
            if (c.traced && cfg.trace_window_lines)
                printf("[trace %3d] window %d lines: %u sweeps, %llu ops "
                       "(%.1f passes over the window)\n", cell_no,
                       cfg.trace_window_lines, c.sweeps,
                       (unsigned long long)c.sweep_ops,
                       (double)c.sweep_ops / (double)cfg.trace_window_lines);
            printf("[trace %3d] rep %d rate %6.1f -> %7.3f GB/s  media p50 "
                   "%7.1f ns [%.1f, %.1f] n=%u  cov %.3f  pre %7.1f  post "
                   "%6.1f  total %7.1f  %s%s\n",
                   cell_no, rep, rate, c.bw_total_gb_s, c.media_p50,
                   c.media_p25, c.media_p75, c.media_n, c.hdm_cov,
                   c.pre_p50, c.post_p50, c.total_p50,
                   c.valid ? "ok" : "INVALID: ", c.valid ? "" : c.why);
            fflush(stdout);
            cell_no++;
        }
    }
    rc = 0;

out:
    /* Stop the pool BEFORE the device is torn down: its workers touch the
     * victim's own PAs, and a thread still storing into that region while
     * tgen_reset() runs is a race with the device's last in-flight reads. */
    if (have_pool) { hi_interf_park(&ipool); hi_interf_stop(&ipool); }
    if (have_hold) { hi_interf_park(&hpool); hi_interf_stop(&hpool); }
    if (nrdw > 0)  { dbl_redirty_park(&rdctl, rdw, nrdw);
                     dbl_redirty_quit(&rdctl, rdw, nrdw); }
    free(rdw);
    /* The drain thread reads the same BAR the teardown below resets, so it
     * goes first — and its own stop leaves the global run control STOPPED,
     * which is what the next process expects to find. */
    if (drain) { (void)hdm_drain_filter(drain, 0, 0); hdm_drain_stop(drain); }
    if (cha_smp) plat_cha_sampler_stop(cha_smp);
    dbl_restore();
    free(wins);
    if (opened) {
        (void)tgen_set_mode(&h, 0);
        (void)tgen_set_rate_mops(&h, 0.0);
        (void)tgen_reset(&h);
        tgen_close(&h);
    }
    if (imc) bw_imc_close(imc);
    if (cha) { plat_cha_uncore_restore(cha); plat_cha_close(cha); }
    if (ibuf) bw_free(ibuf);
    if (buf) bw_free(buf);
    if (exp_finish(ctx) != 0) rc = 1;
    return rc;
}
