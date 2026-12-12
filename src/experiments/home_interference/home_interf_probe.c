/**
 * File: src/experiments/home_interference/home_interf_probe.c
 * Author: Peichen Guo
 * Description:
 *   home_interference probe main: CLI, arenas, the victim walker, the
 *   per-cell sequence and the frozen CSV.
 *   Design spec: doc/specs/2026-08-18-home-interference-ds.zh.md (the
 *   methodology authority -- §3 the victim, §4 the interferer, §5 the rows,
 *   §7 the matrix).  Execution plan:
 *   doc/specs/2026-08-18-home-interference-plan.zh.md.
 *
 *   WHAT IT MEASURES.  A pinned dependent-read victim walks a SINGLE-PASS
 *   blocked-random chain over a multi-GiB extent, so every line it reads is a
 *   cold read served by home (DRAM or device HDM) plus the in-memory directory
 *   -- a "gdir access".  While it walks, a thread
 *   pool on the OTHER socket produces one of seven traffic shapes
 *   (hi_plan.h's hi_group_t) against an address window defined RELATIVE to the
 *   victim's published progress `cur_block`.  The measured quantity is the
 *   victim's per-hop latency in the co-run window minus its own matched solo
 *   pass (delta_p50), per cell.
 *
 *   TWO CHASE ARENAS, ON PURPOSE (ds §3).  solo_before and recovery_after run
 *   on a SEPARATE ring (the donor's random full-cycle affine permutation,
 *   host_bw_lat_probe.c:1483-1506) that the interferer never touches, so it
 *   stays dir=I and needs no per-cell reset.  The co-run window runs on the
 *   single-pass extent, which is rebuilt and flushed at the top of every cell.
 *   The two arenas have different TLB and block locality, so delta carries a
 *   FIXED offset that is not interference -- the `none` group measures it.
 *   That is a known blind spot, not a defect (ds §3, §8.3).
 *
 *   THE CELL SEQUENCE (plan Step 4); its ordering is load-bearing:
 *     extent reset -> solo_before (ring) -> hi_interf_start + release
 *     -> 100 ms ahead pre-fill -> pressure release -> EXTENT_WALK
 *     (warmup then window) -> park pressure -> hi_interf_park/snap/stop
 *     -> recovery_after (ring) -> gates -> one CSV row + raw/<cell>.log.
 *   The interferer pool is created INSIDE the cell and destroyed before
 *   recovery: parked pool workers busy-spin on _mm_pause, so a pool that
 *   existed during solo or recovery would burn package power during exactly
 *   the two phases the delta is measured against.
 *
 *   COUNTERS (plan Task 7, ds §6, WORK-IDLE net).  --cha-group selects one of
 *   BW_PMON_GROUPS' four-event tables (tor_drd default, or snoop) and feeds it
 *   straight to plat_cha_sampler_start_ex() (host_bw_lat_probe.c:1575-1576).
 *   Each cell brackets ONE window with a snapshot pair -- plat_cha_sampler_
 *   read_now() at the start of the co-run window (the same t0 the interferer's
 *   achieved bandwidth and the victim's co_p50 come from) and again at the
 *   end (t1, before anything is parked) -- and the net (end - start) is the
 *   window's own traffic with everything before t0 subtracted out; that is
 *   this repo's WORK-IDLE convention applied to a single bracketed window
 *   (donor: host_bw_lat_probe.c's witness_read/witness_delta pair).  bw_imc_
 *   open()/bw_imc_read() bracket the same [t0,t1] window on the home socket's
 *   iMC for imc_rd_gib/imc_wr_gib.  A counter that fails to open is a WARNING,
 *   never fatal: that cell's columns stay EMPTY (a reader sees NaN, never a
 *   measured zero), exactly as bw_imc_open's own doc comment describes.
 *
 *   WITNESSES (ds §6).  --row h_s1dram: the solo_before pass additionally
 *   brackets iMC CAS, and solo_cas_per_hop (~1.0 expected) proves the chase
 *   reached DRAM instead of staying LLC/L1-resident (donor: run_victim_solo's
 *   cas_per_hop, HBL_SHALLOW_HOP=0.30 threshold reused verbatim as
 *   HI_SHALLOW_CAS_HOP) -- written to the raw cell log and, when it fires the
 *   WARN band, to report.txt.  --row h_hdm: the iMC witness does NOT apply
 *   (the iMC never sees HDM traffic), so the substitute is s1_e1 (the
 *   TOR_DRD-group inserts count on the HDM home socket) > 0, computed only
 *   when --cha-group is tor_drd; with --cha-group snoop that witness is N/A
 *   and the raw log says so rather than guessing.
 *
 *   THE ROWS (ds §5, plus the mirror added 2026-08-18).  --row fixes the home
 *   and the socket placement together; cfg.victim_pkg / cfg.interf_pkg carry
 *   the resolved ids and land in manifest.json:
 *     h_hdm     home = device HDM (hdm_discover), victim + pressure s1,
 *               interferer s0.  The first row measured.
 *     h_s1dram  home = node-1 DRAM, same placement.  The designed DRAM
 *               control -- and the row that pressures DIMMA1 from both
 *               sockets, so it carries the reset warning below and is unrun.
 *     h_s0dram  home = node-0 DRAM, victim + pressure s0, interferer s1.
 *               The exact topological MIRROR of h_s1dram (home local to the
 *               victim, forwarder remote) with no DIMMA1 exposure, so it is
 *               the DRAM control that can actually be run on this rig.
 *               NOTE it is NOT the far-memory row -- see the two below.
 *     h_s0dram_far  home = node-0 DRAM, victim + pressure s1, interferer s0.
 *     h_hdm_far     home = device HDM,  victim + pressure s0, interferer s1.
 *               The two CROSS-SOCKET rows (added 2026-08-20): the victim
 *               reaches a home the OTHER socket owns, breaking ds §5's
 *               "home local to the victim" on purpose.  They exist because
 *               the paper's Inter-C panel and the far half of its Host->HDM
 *               panel have no other source -- every earlier row keeps the
 *               home local, so the campaign produced two Intra-C curves and
 *               no cross-socket one.  The table is now the single place a
 *               topology is declared; see HI_ROWS below.
 *   Nothing else in the probe is socket-literal: every thread placement is a
 *   --*-cpus list, and the s0_eN / s1_eN counter columns always mean literal
 *   socket 0 and socket 1 regardless of which one the victim is on.
 *
 *   OUTPUT: manifest.json / result.csv / raw/cell.*.log / report.txt via
 *   exp_init + exp_finish (include/exp.h).
 */

#include <errno.h>
#include <inttypes.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <pthread.h>
#include <immintrin.h>

#include "exp.h"
#include "platform/plat_samples.h"
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_cha.h"      /* plat_uncore_pin_all / _restore_all */
#include "platform/plat_pmon_sampler.h"
#include "platform/plat_report.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_pmon.h"
#include "coherence/cha_sieve.h"     /* the per-line CHA hammer (G7)        */
#include "coherence/hi_lists.h"      /* the aimed address lists (sfb rows)  */
#include "device/hdm_discover.h"
#include "platform/plat_addr_map.h"  /* the measured PA -> CHA / set table   */

#include "hi_chain.h"
#include "hi_cover.h"      /* press_cover fractions (ldir rows)             */
#include "hi_dev.h"        /* the DEVICE as the sfb probe (sfb_interD_* rows)  */
#include "hi_poke.h"       /* the in-window freshness witness (ds 2026-08-25)  */
#include "device/clst_mon.h" /* the DCOH's state-change port: --clst (ds §14.11 19) */
#include "device/avmm.h"             /* the CLST aliveness read (G18a)          */
#include "device/clst_monitor_host.h" /* CLST_OFF_GLOBAL_TIMER                  */
#include "device/hdm_discover.h"
#include "hi_flush.h"
#include "hi_interf.h"
#include "hi_pair.h"
#include "hi_plan.h"
#include "hi_press.h"
#include "hi_sfb.h"        /* the ldir_sf_busy vocabulary, plan and gates    */
#include "hi_window.h"

#define HI_HP               (2ULL << 20)
#define HI_MAX_CPUS         256
#define HI_MAX_TARGETS      32
#define HI_MAX_CELLS        8192
/* The widest --pmon-passes list.  v2 allowed 1..5 and five entries; the v2.3
 * queue census (ds 2026-08-25 update §5) adds passes 6..35, and the v2.4
 * egress patch (ds 2026-08-26 §3.1-3.2) adds 36 and 37.  A Block B run asks
 * for eleven of them in one invocation.  The cap is the pass count itself
 * because a list may name every pass once and nothing is served by naming one
 * twice -- the counters are re-programmed and re-zeroed per cell either way,
 * so a repeat is just a second cell with the same label. */
/* 87 is the highest v2.5 queue-census pass; 90 leaves the three the plan
 * kept spare.  The per-pass summary is a calloc'd [pass][rung][rel][slot]
 * array, so raising this costs ~9 MiB of heap and nothing on the stack. */
#define HI_SFB_MAX_PASSES   90

/* The CSV / manifest name of a vcore set.  Three call sites used to spell
 * the same ternary; a fourth set would have silently printed "xsnp". */
static const char *vcore_set_name(int set)
{
    switch (set) {
    case BW_VCORE_SET_REMOTE:  return "remote";
    case BW_VCORE_SET_OFFCORE: return "offcore";
    case BW_VCORE_SET_RFO:     return "rfo";      /* E8a, the write probe */
    default:                   return "xsnp";
    }
}


/* report.txt's per-pass X/Y table; defined next to the writer that fills it. */
typedef struct sfb_summary sfb_summary_t;
#define HI_MAX_BINS         4096
#define HI_MIN_SAMPLE_SLOTS 65536ull
#define HI_BLOCK_DECILES    10

/* Per-sample ring start stride, in slot space (donor: HBL_START_STRIDE).  n
 * is a power of two and the stride is odd, so sample k's start slot
 * k*STRIDE mod n spreads the samples over the whole ring instead of
 * re-walking one L1-resident cycle. */
#define HI_START_STRIDE     16777259ull

/* Same numbers as the donor's HBL_SAT_TARGET_FRAC / HBL_OVR_TARGET_FRAC
 * (host_hdm_bw_lat_probe.c:112-113); hi_plan.h's gate bits name them. */
#define HI_SAT_TARGET_FRAC  0.90
#define HI_OVR_TARGET_FRAC  1.05
/* HI_GATE_NO_RECOVERY band, the donor's exactly (HBL_RECOVERY_ABS_NS /
 * HBL_RECOVERY_REL, host_bw_lat_probe.c:103-104): max(20 ns, 15 % of solo).
 * A flat 5 % would be ~4.6 ns on the donor's own local solo ring chase (p50
 * 92.4-96.9 ns over 70 cells, log/host_bw_lat/refine1/) -- below this rig's
 * run-to-run drift -- so it would fire on healthy cells and make the
 * README's own --strict invocation exit non-zero. */
#define HI_RECOVERY_ABS_NS  20.0
#define HI_RECOVERY_REL     0.15
#define HI_BIN_S            0.100   /* pressure short-bin width (donor)      */
#define HI_VICTIM_TIMEOUT_S 600.0   /* a whole-extent reset takes seconds    */
#define HI_WALK_SLACK_S     5.0     /* bin loop bail-out past the window     */
#define HI_READY_TIMEOUT_S  30.0    /* a thread must pin+ramp inside this    */

/* Extent budget gate (ds §3): the single-pass walk must not run out of chain
 * before the window closes.  The constant is the OPTIMISTIC per-hop floor --
 * the fastest the walk could possibly go -- and 1.2 is the slack factor.
 *
 * TWO FLOORS, BECAUSE THE TWO FAMILIES READ FROM DIFFERENT PLACES.  An h_*
 * victim's every hop is a cold home read and cannot beat ~85 ns on this rig.
 * A path1 v3 probe reads another core's L2, which is faster -- and faster
 * still when an inwin_rd interferer demotes the holder's M to S and the read
 * becomes a plain L3 hit.  Measured 2026-08-20 on the calibration run
 * (log/path1_bw_lat/l2f_calib_*): `none` 67.9 ns/hop, `inwin_rd` 57.6, and
 * that cell walked 2.1 GB inside a 2 s window plus a 1 s warmup and set
 * HI_GATE_EXHAUSTED against a 3 GiB extent.  85 ns/line would have sized that
 * extent at 2.7 GB and called it sufficient. */
#define HI_BUDGET_LINE_NS       85.0
#define HI_BUDGET_LINE_NS_L2F   50.0
#define HI_BUDGET_SLACK     1.2

/* ds §6 witness threshold for --row h_s1dram: below this, the solo pass's
 * iMC read-CAS-per-hop shows the chase never really left LLC/L1 for DRAM.
 * The donor's own gate value (HBL_SHALLOW_HOP, host_bw_lat_probe.c:105),
 * reused verbatim -- ds §6 asks for "solo cas_per_hop ~= 1", and this is the
 * donor's operational threshold for "far from 1", not a new number. */
#define HI_SHALLOW_CAS_HOP  0.30

/* ------------------------------------------------------------------ */
/* THE ROW TABLE                                                       */
/* ------------------------------------------------------------------ */
/* One row = one topology: which memory is the home, and which socket the
 * victim + pressure sit on (the interferer always gets the other one).  This
 * used to be eight separate strcmp chains scattered down the file -- the
 * validation, the socket pair, the memory node, the default mid rung, the
 * config print, the iMC-witness gate, the imc_open hint -- and adding a
 * topology meant finding all eight.  Two of them were missed the first time,
 * which is how `victim_pkg` came to be recorded from the row NAME rather than
 * from where the threads actually ran (2026-08-20): a run placed on the other
 * socket by --victim-cpu wrote a manifest that named the wrong socket, and
 * nothing in the artifact said so.
 *
 * ADDING A TOPOLOGY IS ONE LINE HERE.  The two `_far` rows added 2026-08-20
 * are the cross-socket cases the figure set needs -- the victim reaches a home
 * the OTHER socket owns:
 *
 *   name          home            victim+pressure   interferer   figure panel
 *   h_s1dram      node-1 DRAM     s1                s0           Intra-C
 *   h_s0dram      node-0 DRAM     s0                s1           Intra-C mirror
 *   h_s0dram_far  node-0 DRAM     s1                s0           Inter-C
 *   h_hdm         device HDM      s1                s0           Host->HDM near
 *   h_hdm_far     device HDM      s0                s1           Host->HDM far
 *
 * h_s0dram is NOT the far-memory row and never was: ds §5's placement rule is
 * "victim + pressure on the victim socket, interferer on the other one", so
 * every original row keeps the home LOCAL to the victim and h_s0dram is the
 * DIMMA1-free MIRROR of h_s1dram, not its remote twin.  The `_far` rows break
 * that rule on purpose, and they are the only rows that do.
 *
 * THE path1 v3 ROWS, ADDED 2026-08-20 (spec:
 * doc/specs/2026-08-20-path1-l2-forward-bwlat-ds.zh.md).  p1_intraC and
 * p1_interC change what the probe READS, not how it is measured: the extent
 * is swept ahead of the probe by a HOLDER POOL, so every line the probe
 * reaches is dirty in another core's L2 and its read is a cache-to-cache
 * forward instead of a home access.  Three things follow, and all three are
 * declared in this table rather than on the command line:
 *
 *   - The interferer sits on the HOLDER's socket, not on "the other one".
 *     Every h_* row above puts the interferer across the link from the
 *     victim; here the conflict has to land on the cache the probe is
 *     reading FROM, so interf_pkg comes from holder_pkg.  That is why the
 *     table now carries holder_pkg instead of deriving everything from
 *     victim_pkg.
 *   - The pressure generator is a different machine.  A streaming worker
 *     reads cold memory, which is the wrong x axis for a forwarding curve,
 *     so these rows drive hi_pair (ds §3.4) and leave --pressure-cpus empty.
 *   - The forwarding witness needs a per-row counter set: an INTRA-socket
 *     forward retires as MEM_LOAD_L3_HIT_RETIRED.XSNP_FWD, a CROSS-socket
 *     one as an L3 MISS that XSNP cannot see at all (bw_pmon.h,
 *     BW_VCORE_SET_REMOTE).  Naming the set per row is what stops Inter-C
 *     from reporting "no forwards" for a run that is nothing but forwards.
 *
 * mem_node < 0 means "discover the HDM node at run time" (hdm_discover). */
typedef struct {
    const char *name;
    int         victim_pkg;      /* socket the victim + pressure run on   */
    int         mem_node;        /* < 0 -> hdm_discover()                 */
    const char *home_label;      /* for the config print                  */
    const char *victim_targets;  /* default mid rung when --victim-targets is absent */
    /* ---- path1 v3 only; 0 / NULL / -1 on every h_* row ---------------- */
    int         l2f;             /* 1 = holder-pool row (ds §2)           */
    int         holder_pkg;      /* socket of holders + interferer + pair
                                  * holders; -1 = "1 - victim_pkg"        */
    int         vcore_set;       /* BW_VCORE_SET_* for G1; -1 = no witness */
    int         probe_cpu;       /* default --victim-cpu; -1 = required   */
    const char *holder_cpus;     /* default --holder-cpus                 */
    const char *interf_cpus;     /* default --interf-cpus                 */
    const char *pair_cpus;       /* default --pair-cpus, "consumers/holders" */
    /* ---- GDir bw-lat only; 0 / NULL on every other row ---------------- */
    int         gdir;            /* 1 = GDir row (ds 2026-08-21 §3.1)     */
    const char *press_cpus;      /* default --pressure-cpus for this row  */
    /* ---- LDir bw-lat only; 0 / -1 on every other row ------------------ */
    int         ldir;            /* 1 = ldir row: l2f machinery + press_mode */
    int         cover_cpu;       /* the shared-mode retire thread's cpu   */
    /* ---- ldir_sf_busy only (ds 2026-08-21-ldir-sf-busy §3.7); 0 / NULL /
     * -1 on every other row.  APPENDED, so every row above keeps its
     * positional initializer and gets these zero-filled.
     *
     * WHY THE PRESSURE HAS TWO CPU LAYOUTS.  --press-owner says WHOSE copy
     * the pressured SF entry tracks, and that decides which socket the party
     * holding it sits on: `home` keeps everything on the home socket, `xsock`
     * moves the HOLDER (or the whole cold-read pool) to the other one.
     *
     * AND THE REQUESTER MOVES WITH IT ON AN `alloc` LINE -- corrected
     * 2026-08-23, this comment used to claim the requester always stays home.
     * A `fwd` pressure has two parties, so `xsock` can move the pair-HOLDER
     * and leave the consumer (the requester) on the home socket.  An `alloc`
     * cold-read pool is ONE party: it is both requester and owner, so
     * sfb_pool_xsock necessarily puts the requester across UPI, and ds §3.4's
     * table says exactly that -- `alloc.xsock`'s requester is "另一个 socket
     * 的核（冷读池）" and its incidental traffic is "RRQ、UPI、iMC".
     *
     * THE CONSEQUENCE IS A GATE GAP, NOT A ROW BUG.  Pass 1 counts ONE
     * ingress queue and sfb_queue() picks it from the PROBE's path, so on a
     * line whose pressure arrives on the other queue G8 and G10 cannot
     * witness it and fail by construction -- measured on three of the eight
     * host lines.  Do not "fix" it by moving the pool back to the home
     * socket: that would silently make `alloc.xsock` a second copy of
     * `alloc.home`.  doc/opened_issues/ldir_sf_busy/gate_witness_queue.md has
     * the queue table, the evidence and what a real fix has to decide. */
    int         sfb;             /* 1 = an ldir_sf_busy row               */
    const char *sfb_pair_xsock;  /* --pair-cpus for --press-site xsock    */
    const char *sfb_pool_xsock;  /* --pressure-cpus for --press-site xsock */
    int         sfb_hammer_cpu;  /* the CHA hammer / purity-sample core    */
    /* ---- v2, the DEVICE PRESSURE's two host roles (ds §3.7) -------------
     * @sfb_press_holder: `fwd.dev`'s SECOND holder pool, which keeps the
     *   pressure arena M in front of port 0 so the device's reads HIT the
     *   snoop filter.  It sits on the cores the `*.host` pressure would have
     *   used -- the two never run in the same cell.  NULL where the row has
     *   no device pressure (the RS-home rows, ds §3.4 rule 2).
     * @sfb_p0_poll_cpu: the core that polls port 0's BSTAT cursor on a HOST
     *   probe row, where there is no port-1 poller to piggyback on.  -1 on a
     *   device row: there the ONE poller thread reads both ports. */
    const char *sfb_press_holder;
    int         sfb_p0_poll_cpu;
    /* ---- ldir_sf_busy DEVICE rows (plan 2026-08-23-ldir-sf-busy-device-rows
     * Task 5); 0 / -1 on every host row.  The probe is the CXL device on
     * port 1 walking a walker family (hi_dev.h); the "victim cpu" of such a
     * row is the BSTAT POLLER's core, which must sit off the holder socket. */
    int         sfb_dev;         /* 1 = the probe is the device              */
    int         sfb_dev_hint;    /* TGEN_HINT_RD_NC (_nc) / RD_SHARED (_c)    */
    int         sfb_poll_cpu;    /* default --victim-cpu = the poller        */
} hi_row_desc_t;

/* CPU MAP OF THIS RIG, which every literal below is read against: S0 holds
 * physical cores 0-31 (SMT siblings 64-95), S1 holds 32-63 (siblings 96-127).
 * No role ever gets an SMT sibling of another role's core -- two threads of
 * one core share an L2, so a holder placed on a sibling adds no cache. */
static const hi_row_desc_t HI_ROWS[] = {
    /* Both DRAM rows share the 40 GiB/s mid rung: node 0 and node 1 are the
     * same DIMM population on this rig.  HDM's ceiling is far lower. */
    { "h_s1dram",     1,  1, "node 1 DRAM",             "0 40",
      0, -1, -1, -1, NULL, NULL, NULL,   0, NULL,  0, -1,
      0, NULL, NULL, -1,
      0, 0, -1 },
    { "h_s0dram",     0,  0, "node 0 DRAM",             "0 40",
      0, -1, -1, -1, NULL, NULL, NULL,   0, NULL,  0, -1,
      0, NULL, NULL, -1,
      0, 0, -1 },
    { "h_s0dram_far", 1,  0, "node 0 DRAM",             "0 40",
      0, -1, -1, -1, NULL, NULL, NULL,   0, NULL,  0, -1,
      0, NULL, NULL, -1,
      0, 0, -1 },
    { "h_hdm",        1, -1, "device HDM (discovered)", "0 10",
      0, -1, -1, -1, NULL, NULL, NULL,   0, NULL,  0, -1,
      0, NULL, NULL, -1,
      0, 0, -1 },
    { "h_hdm_far",    0, -1, "device HDM (discovered)", "0 10",
      0, -1, -1, -1, NULL, NULL, NULL,   0, NULL,  0, -1,
      0, NULL, NULL, -1,
      0, 0, -1 },
    /* path1 v3.  The pressure rungs are a PLACEHOLDER ladder: ds §7 step 3
     * calibrates the pairs' unpaced ceiling first and the campaign script
     * then passes the real rungs.  Home is node 1 for Intra-C (the panel is
     * nominally same-socket, ds §11.3) and node 0 for Inter-C. */
    { "p1_intraC",    1,  1, "node 1 DRAM (L2 forward, intra-socket)",
      "0 2 5 10 20 unpaced",
      1,  1, BW_VCORE_SET_XSNP,   36, "32-35,53-59", "60-63", "37-44/45-52",
      0, NULL,  0, -1,
      0, NULL, NULL, -1,
      0, 0, -1 },
    { "p1_interC",    1,  0, "node 0 DRAM (L2 forward, cross-socket)",
      "0 2 5 10 20 unpaced",
      1,  0, BW_VCORE_SET_REMOTE, 36, "8-27",        "28-31", "37-44/0-7",
      0, NULL,  0, -1,
      0, NULL, NULL, -1,
      0, 0, -1 },
    /* THE LDir bw-lat ROWS, ADDED 2026-08-21 (spec:
     * doc/specs/2026-08-21-ldir-bwlat-ds.zh.md §4.0; plan
     * doc/specs/done/2026-08-21-ldir-bwlat-plan.zh.md).  The p1_* rows' probe /
     * holder / pair placement, inherited word for word -- the panels are the
     * same four -- with two changes:
     *   - the INTERFERER IS RETIRED (interf_cpus NULL; --groups other than
     *     `none` is refused): the third party IS the pressure, and
     *     --press-mode says whether it walks its own disjoint arena (`unrel`,
     *     the path1 v3 `none` construction) or the probe's own lead window
     *     (`shared`, hi_pair's shared shape);
     *   - the holder gets --holder-mode: `once` (path1 v3) or `redirty`
     *     (re-writes the lead window until the probe arrives, ds §3.2), and
     *     defaults to redirty under `shared`.
     * cpu 60 is the retire thread that turns the consumers' cover bitmaps
     * into press_cover (hi_pair.h): on the probe's socket and free in both
     * modes on both rows (the p1_* rows used 60-63 for the interferer, which
     * these rows do not have).  The ladder is path1 v3's calibrated one; ds
     * §4.2 says the `shared` ceiling comes from the smoke and the runner
     * passes the real rungs. */
    { "ldir_intraC",  1,  1, "node 1 DRAM (LDir forward, intra-socket)",
      "0 2 5 10 20 40 60 80 unpaced",
      1,  1, BW_VCORE_SET_XSNP,   36, "32-35,53-59", NULL,    "37-44/45-52",
      0, NULL,  1, 60,
      0, NULL, NULL, -1,
      0, 0, -1 },
    { "ldir_interC",  1,  0, "node 0 DRAM (LDir forward, cross-socket)",
      "0 2 5 10 20 40 60 80 unpaced",
      1,  0, BW_VCORE_SET_REMOTE, 36, "8-27",        NULL,    "37-44/0-7",
      0, NULL,  1, 60,
      0, NULL, NULL, -1,
      0, 0, -1 },
    /* THE ldir_sf_busy ROWS, ADDED 2026-08-22 (spec:
     * doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md §3.7).  They inherit the
     * ldir rows' probe -- a read answered by a forward out of another core's
     * L2 -- and change ONE thing: where the pressure's addresses land.
     *
     * Every earlier row let the PA->CHA hash scatter its pressure over 32
     * slices, which works out to one request per CHA per 23 ns and leaves
     * every snoop filter idle.  These rows ENUMERATE the lines that home to
     * one slice (include/coherence/hi_lists.h) and put all of the pressure
     * there, so the question "does a busy snoop filter make a bystander
     * queue" can be asked of a snoop filter that is actually busy.
     *
     * WHAT IS NOT AN AXIS HERE.  press_mode is always `unrel` (the pressure
     * never walks the probe's own lines -- that is ldir_bw_lat's experiment),
     * and holder_mode is always `once` per lap (the pressure does not touch
     * the ring, so there is nothing to re-dirty against).  What IS an axis is
     * the product --press-sf x --victim-owner x --cha-rel, and ONE INVOCATION
     * IS ONE (row, press_sf, victim_owner, press_site) LINE of the figure:
     * --cha-rel takes a list, because `same` and `diff` must be collected
     * trial by trial (hi_sfb.h, hi_sfb_plan).
     *
     * The ladder is the ldir rows'; ds §4.1 says the real rungs come from the
     * queue smoke, and the runner passes them. */
    { "sfb_intraC",   1,  1, "node 1 DRAM (LDir forward, pressure aimed at one CHA)",
      "0 2 5 10 20 40 60 80 unpaced",
      1,  1, BW_VCORE_SET_XSNP,   36, "32-35,53-59", NULL,    "37-44/45-52",
      0, "37-52",  0, -1,
      1, "37-44/0-7", "0-15", 60, "37-44", 61,
      0, 0, -1 },
    /* THE CROSS-SOCKET ROW, FLIPPED 2026-08-24 (ds §3.7 v2.1).  v1 homed the
     * line on s0 and probed from s1; that put CHA X on the socket whose snoop
     * filter never tracks the device, so the whole victim_owner axis was
     * closed on this row.  v2.1 flips it: the line is homed on s1 (LS, the
     * device's socket), the PROBE moves to s0 and crosses UPI (its request
     * enters CHA X through RRQ, G1's witness stays the REMOTE set), and every
     * party that must reach CHA X sits on s1 -- the holder pool, the `*.host`
     * pressure, the hammer.  The `xsock` site is retired here with the old
     * orientation (its data is archived as interC_v1, ds §7): both xsock CPU
     * lists are NULL and the CLI refuses --press-site xsock by name.  Port 0's
     * BSTAT poller sits on s0 (off the holder socket), like the device rows'. */
    { "sfb_interC",   0,  1, "node 1 DRAM (LDir forward, cross-socket probe, pressure aimed at one CHA)",
      "0 2 5 10 20 40 60 80 unpaced",
      1,  1, BW_VCORE_SET_REMOTE, 4,  "40-51",       NULL,    "32-39/52-59",
      0, "32-39,52-59",  0, -1,
      1, NULL, NULL, 63, "32-39", 30,
      0, 0, -1 },
    /* THE DEVICE ROWS (ds 2026-08-21-ldir-sf-busy §3.2, §3.7; plan
     * 2026-08-23-ldir-sf-busy-device-rows).  The probe is the CXL device:
     * port 1 walks a walker family -- CHA X's set-half 0 inside one 1 GiB
     * window -- under TGEN_MODE_SERIALIZE, and a host thread on `probe_cpu`
     * (the POLLER, ds §3.7's "轮询" core, off the holder socket) publishes its
     * cursor from BSTAT.  victim_pkg = 1 is the DEVICE's socket (req_sock):
     * an interCD row's line is homed on S0, so its probe enters S1 CHA X'
     * through PRQ and reaches S0 CHA X over UPI through RRQ (ds §5.1).  The
     * holder, the home-side pools and the hammer sit on the HOME socket. */
    { "sfb_interD_nc", 1,  1, "node 1 DRAM (LDir forward, device probe RdCurr, pressure aimed at one CHA)",
      "0 2 5 10 20 40 60 80 unpaced",
      1,  1, -1,                  30, "48-59",       NULL,    "32-39/40-47",
      0, "32-47",  0, -1,
      1, "32-39/0-7", "0-15", 60, "32-39", -1,
      1, TGEN_HINT_RD_NC,     30 },
    { "sfb_interD_c",  1,  1, "node 1 DRAM (LDir forward, device probe RdShared, pressure aimed at one CHA)",
      "0 2 5 10 20 40 60 80 unpaced",
      1,  1, -1,                  30, "48-59",       NULL,    "32-39/40-47",
      0, "32-47",  0, -1,
      1, "32-39/0-7", "0-15", 60, "32-39", -1,
      1, TGEN_HINT_RD_SHARED, 30 },
    { "sfb_interCD_nc", 1, 0, "node 0 DRAM (LDir forward, device probe RdCurr, pressure aimed at one CHA)",
      "0 2 5 10 20 40 60 80 unpaced",
      1,  0, -1,                  36, "8-19",        NULL,    "0-7/20-27",
      0, "0-7,20-27",  0, -1,
      1, "0-7/37-44", "37-52", 31, NULL, -1,
      1, TGEN_HINT_RD_NC,     36 },
    { "sfb_interCD_c",  1, 0, "node 0 DRAM (LDir forward, device probe RdShared, pressure aimed at one CHA)",
      "0 2 5 10 20 40 60 80 unpaced",
      1,  0, -1,                  36, "8-19",        NULL,    "0-7/20-27",
      0, "0-7,20-27",  0, -1,
      1, "0-7/37-44", "37-52", 31, NULL, -1,
      1, TGEN_HINT_RD_SHARED, 36 },
    /* v2.6 F3 / v2.5 E3 (ablation ds §2.3, attribution ds §2.1): `_c` with one
     * word changed -- port 1 asks for RdOwn, so the DCOH installs the line in
     * E and home sees InvOwn (0x504, uncore guide Table 3-4 p348) instead of
     * RdCode.  Same requester, same door, same storm, a third opcode.
     *
     * EVERY OTHER FIELD IS `_c`'s, CHARACTER FOR CHARACTER, and that is the
     * point: the two rows differ in exactly one column, so a Delta between
     * them is the opcode's and nothing else's.  The holder now has to
     * invalidate an E copy across the CXL link on every lap, which is where
     * this row is most likely to fail -- G2 catches it, and the ds says
     * record "not executable" rather than adding holder cores. */
    { "sfb_interCD_o",  1, 0, "node 0 DRAM (LDir forward, device probe RdOwn, pressure aimed at one CHA)",
      "0 2 5 10 20 40 60 80 unpaced",
      1,  0, -1,                  36, "8-19",        NULL,    "0-7/20-27",
      0, "0-7,20-27",  0, -1,
      1, "0-7/37-44", "37-52", 31, NULL, -1,
      1, TGEN_HINT_RD_OWNED, 36 },
    /* THE GDir bw-lat ROWS, ADDED 2026-08-21 (spec:
     * doc/specs/2026-08-21-gdir-bwlat-ds.zh.md §3.1).  They ask the OPPOSITE
     * question to p1_*: not "what does a forward cost", but "what does a
     * genuinely cold read -- nobody holds the line, home must read the
     * directory and the media -- cost under load".  So there is NO holder
     * pool (holder_mode = off, ds §2.2) and the probe is the same single-pass
     * chase the h_* rows use.
     *
     * WHAT IS NEW IS THE PRESSURE, and it is one pool with two address
     * spaces (--press-mode, ds §2.3):
     *   unrel   its own region, disjoint from the extent -- STRUCTURAL load,
     *           the queueing curve.  Same shape as the h_* rows, which is
     *           what makes the 2026-08-20 `none` runs salvageable as this
     *           mode's read curve (ds §3.2) instead of being re-measured.
     *   shared  the probe's own extent, a fixed Wa blocks AHEAD of it --
     *           SAME-ADDRESS competition.  Every line the pressure touches is
     *           one the probe is about to read.
     *
     * PRESSURE SITS ON THE PROBE'S SOCKET, on all three rows.  That is this
     * experiment's definition of "the same path" (ds §2.3): one home, one
     * mesh, one iMC.  It is the opposite of the h_* rows' interferer, which
     * always sat across the link -- and it is why these rows declare their
     * own pressure cpu list here rather than inheriting one.
     *
     * The probe is cpu 36 and the pressure pool is 37-40: FOUR workers, not
     * the h_* rows' sixteen, because `shared` mode's ceiling is the probe's
     * own extent rate (~0.6 GiB/s, plan §0.4) and sixteen wave-paced workers
     * cannot deliver a rate that low smoothly -- the pacing quantum would be
     * a burst per millisecond, which is the granularity trap path1 v2 already
     * walked into (project memory: interferer wave-granularity).  The
     * `unrel_wr` control shares the list so both modes report the same
     * generator. */
    { "gdir_intraC",  1,  1, "node 1 DRAM (cold read, same-socket pressure)",
      "0 2 5 10 20 40 60 80 100 120 140",
      0, -1, -1, 36, NULL, NULL, NULL,   1, "37-40",  0, -1,
      0, NULL, NULL, -1,
      0, 0, -1 },
    { "gdir_interC",  1,  0, "node 0 DRAM (cold read, cross-socket home)",
      "0 2 5 10 20 40 60 80 100 120 140",
      0, -1, -1, 36, NULL, NULL, NULL,   1, "37-40",  0, -1,
      0, NULL, NULL, -1,
      0, 0, -1 },
    { "gdir_hdm",     1, -1, "device HDM, host bias (cold read)",
      "0 2 5 10 20 30 40",
      0, -1, -1, 36, NULL, NULL, NULL,   1, "37-40",  0, -1,
      0, NULL, NULL, -1,
      0, 0, -1 },
};
#define HI_NROWS ((int)(sizeof(HI_ROWS) / sizeof(HI_ROWS[0])))

static const hi_row_desc_t *hi_row_find(const char *row)
{
    int i;
    if (!row) return NULL;
    for (i = 0; i < HI_NROWS; i++)
        if (!strcmp(row, HI_ROWS[i].name)) return &HI_ROWS[i];
    return NULL;
}

/* Is this --row homed in host DRAM rather than device HDM?  Only the DRAM
 * rows have a working iMC, so this is the gate on every ds §6 iMC witness --
 * the HDM rows fall back to the TOR_DRD substitute instead. */
static int hi_row_is_dram(const char *row)
{
    const hi_row_desc_t *r = hi_row_find(row);
    return r && r->mem_node >= 0;
}

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *row;                 /* h_s1dram | h_s0dram | h_hdm         */
    const char *groups;
    const char *interf_targets;
    const char *victim_targets;
    int         reps;
    int         victim_cpu;
    const char *pressure_cpus;
    const char *interf_cpus;
    int         interf_threads;
    const char *extent_bytes;
    const char *ring_bytes;
    const char *interf_region_bytes;
    int         wb_blocks;
    int         wa_blocks;
    int         w_in_blocks;
    int         pin_uncore;
    const char *pressure_ws_bytes;
    const char *chunk_bytes;
    int         hops;
    int         min_samples;
    double      solo_s;
    double      warmup_s;
    double      window_s;
    double      recovery_s;
    const char *cha_group;
    long long   seed_cli;
    int         strict;
    /* ---- path1 v3 (ds §2, §3.1, §3.4) ------------------------------- */
    const char *holder_cpus;       /* the holder pool                     */
    const char *pair_cpus;         /* "consumers/holders" for hi_pair     */
    int         interf_chunk_lines; /* 0 = HI_CHUNK_LINES; l2f wants 16   */
    /* ---- GDir bw-lat (ds 2026-08-21 §2.2, §2.3) --------------------- */
    const char *press_mode_s;      /* unrel | shared                      */
    const char *press_op_s;        /* rd | wr                             */
    const char *probe_op_s;        /* read | write (E8a)                  */
    int         probe_write;       /* resolved                            */
    const char *holder_mode_s;     /* off | stale (stale: ds §11.1)       */

    /* resolved */
    uint64_t extent_b, ring_b, interf_region_b, pressure_ws_b, chunk_b;
    uint64_t extent_blocks, ring_slots;
    uint64_t seed;
    int      cha_gid;             /* resolved bw_pmon_group_t                */
    uint32_t groups_mask;
    double   itgt[HI_MAX_TARGETS];
    int      nitgt;
    double   vtgt[HI_MAX_TARGETS];
    int      nvtgt;
    int      mem_node;
    const hi_row_desc_t *rowd;    /* the row table entry --row names        */
    int      victim_pkg;          /* socket the ROW asks the victim to use   */
    int      interf_pkg;          /* socket the ROW asks the interferer to use*/
    /* WHAT ACTUALLY HAPPENED, read back from the cpu lists (2026-08-20).
     * The two above come from the row NAME; these come from plat_cpu_pkg() on
     * the threads this run really pinned.  They differ whenever a caller
     * overrides --victim-cpu / --interf-cpus, and BOTH pairs go into
     * manifest.json -- a run whose manifest names a socket it did not use is
     * how an analysis silently attributes a number to the wrong topology. */
    int      victim_pkg_actual;
    int      interf_pkg_actual;
    int      pcpu[HI_MAX_CPUS], npcpu;
    int      icpu[HI_MAX_CPUS], nicpu;
    /* ---- path1 v3 resolved ------------------------------------------ */
    int      l2f;                        /* the row's own flag, copied     */
    int      hcpu[HI_MAX_CPUS], nhcpu;   /* holder pool                    */
    int      holder_none;                /* --holder-cpus none (F2)        */
    int      ccpu[HI_MAX_CPUS], nccpu;   /* pair consumers                 */
    int      qcpu[HI_MAX_CPUS], nqcpu;   /* pair holders                   */
    double   holder_share_kib;           /* Wa x 2 MiB / nhcpu, ds §2      */
    int      vcore_set;                  /* BW_VCORE_SET_*, or -1          */
    const char *vcore_set_s;             /* --vcore-set: row | offcore     */
    /* ---- GDir bw-lat resolved --------------------------------------- */
    int      gdir;                       /* the row's own flag, copied     */
    int      press_shared;               /* 1 = shared, 0 = unrel          */
    int      press_wr;                   /* 1 = RFO, 0 = load              */
    /* ---- ldir_bw_lat (ds 2026-08-21 §2, §3.2, §3.4) ------------------ */
    int           cover_cpu;             /* --cover-cpu; -1 = the row's    */
    int           ldir;                  /* the row's own flag, copied     */
    int           holder_redirty;        /* 1 = redirty, 0 = once          */
    hi_press_op_t press_ops[2];          /* --press-op rd,wr -> the ladder */
    int           npress_ops;
    /* ---- ldir_sf_busy (ds 2026-08-21-ldir-sf-busy) ------------------- */
    const char *press_sf_s;        /* fwd | alloc                          */
    const char *victim_owner_s;    /* host | dev                           */
    const char *press_site_s;      /* home | xsock                         */
    const char *dev_hint_s;        /* RdOwn | RdShared                     */
    const char *campaign_s;        /* quick | normal (manifest only)       */
    int         num_of_slices;     /* the IP's NUM_OF_SLICES (manifest only)*/
    /* THE RETIRED v1 SPELLING, kept until the v2 normal campaign has run and
     * the RUNBOOK is updated (ds §11 item 8).  NULL unless given: a v1 command
     * line must reproduce a v1 run, and giving both spellings inconsistently
     * is REFUSED rather than silently resolved. */
    const char *press_owner_s;     /* home | xsock | dev  (deprecated)     */
    const char *cha_rel_s;         /* a LIST: diff,same[,same_set]         */
    const char *cha_x_s;           /* auto | N                             */
    const char *cha_y_s;           /* auto | N                             */
    const char *walk_map;          /* the measured addr_map.txt            */
    const char *pmon_passes_s;     /* a list: 1,2,3,4                      */
    const char *ingress_side_s;    /* home | req                           */
    const char *press_release_s;   /* victim | flush | cleanevict          */
    double      mix_ratio_cli;     /* --mix-ratio: r, the device's share    */
    const char *sfb_bytes;         /* the scan pool the lists are cut from */
    int         ring_lines, ring_block, same_set_k, same_set_band;
    int         hammer_cpu, calib_only, pass34_all;
    long        arena_lines_cli;   /* --arena-lines; 0 = the generator's   */
    int         arena_band_k;      /* --arena-band-k; 0 = the whole half   */
    /* ---- v2.1's PIN CONSTRUCTION (ds §14) ---------------------------------
     * @pin_ways is P, the ways a HOST pool holds in every set of the band so
     * that P + N_dev crosses the 25 the snoop filter has.  0 = no pin pool,
     * which is every line but the two v2.1 ones.  @pin_gib_s is that pool's
     * commanded consumer rate; -1 = NOT GIVEN, which is refused, and an
     * explicit 0 means "spawn the pool but leave it parked" -- the static-pin
     * point of the pin-rate smoke (ds §14.5 step 3), which is a different
     * cell from having no pin pool at all. */
    int         pin_ways;
    double      pin_gib_s;
    /* ---- the CLST witness (--clst, 2026-08-25) ---------------------------
     * THE ONLY INSTRUMENT THAT CAN SEE A BACK-INVALIDATION.  Everything else
     * on this row watches the HOST side, where a device eviction shows up as
     * the device's RE-FETCH -- which never happens if the device was not
     * invalidated in the first place, so a host-side zero cannot tell "the
     * filter did not evict it" from "it did and the device did not notice".
     * CLST is the DCOH's own state-change notification port, so a beat with
     * `ip = valid -> I, src = host` IS the back-invalidate, seen at the device.
     *
     * OPT-IN, and it has to be: the monitor is a process singleton (its
     * counters are static globals, CLAUDE.md), it costs a poll thread on a
     * dedicated core, and every row that does not need it must not pay for
     * it. */
    int         clst;
    int         clst_nofilter;
    int         clst_cpu;
    /* ---- device_tracked_driver (ds 2026-08-25) ---------------------------
     * Which leg walks the ARENA and how, and the in-window freshness witness.
     * Defaults reproduce v2.1 byte for byte: port 0, pressure, no pokes. */
    int         arena_port;        /* --arena-port 0|1                     */
    const char *arena_mode_s;      /* --arena-mode pressure|serialize      */
    int         arena_serialize;   /* resolved from arena_mode_s           */
    int         poke_us;           /* --poke-us; 0 = off                   */
    int         poke_cpu;          /* --poke-cpu; required when poke_us > 0 */
    /* --arena-band-bits: which set-index bits the arena's band may vary over.
     * 0 = every bit (the adjacent band, this probe's behaviour before
     * 2026-08-26).  HI_LISTS_ALLOW_DCOH (0x7fd) is the DCOH-safe value. */
    int         arena_band_bits;
    /* resolved */
    int              sfb;
    hi_sfb_sf_t      press_sf;
    hi_sfb_own_t     press_own;    /* victim_owner: host | dev             */
    hi_sfb_site_t    press_site;   /* where a HOST requester sits          */
    hi_sfb_hint_t    press_hint;   /* device pressure only; NONE otherwise */
    hi_sfb_rel_t     rels[HI_SFB_NREL];
    int              nrels;
    int              release;      /* hi_sfb_release_t, or -1 for `fwd`    */
    int              passes[HI_SFB_MAX_PASSES], npasses;
    int              cha_x, cha_y;
    int              home_sock, req_sock;
    /* --ingress-side (ds §5.1).  A cross-socket probe touches TWO CHAs: the
     * requester-side slice X' it enters through IRQ, and the home slice X it
     * reaches over UPI through RRQ.  One PMON group cannot count both queues,
     * so pass 1 watches one HOP per run: 0 = the home side (the snoop filter
     * under test, and the default), 1 = the requester side.  Ignored on a
     * same-socket row, where the two are the same box. */
    int              req_side;
    uint64_t         sfb_b;
    plat_addr_map_t  amap;
    double           list_purity_min, list_calib_s;
    long             arena_lines_want;
    uint64_t         arena_block;  /* entries per block of the arena cursor */
    /* ---- the device rows (plan 2026-08-23-ldir-sf-busy-device-rows) ------ */
    const char      *bdf_s;        /* --bdf                                */
    const char      *m2_log, *m3_dir; /* ds §4.3 step 0 (b)(c) evidence paths */
    int              sfb_dev;      /* resolved from the row: the PROBE is   */
    int              dev_hint;     /* TGEN_HINT_RD_NC / RD_SHARED (port 1)  */
    /* ---- v2: the device as the PRESSURE (ds §3.4) ------------------------
     * @dev_press is "port 0 is generating the load", which is now possible on
     * a HOST probe row too; @dev_p0_only is that case -- the device is opened
     * and port 0 armed while port 1 stays idle.  @dev_hint_tgen is port 0's
     * TGEN hint word, resolved from @press_hint. */
    int              dev_press, dev_p0_only, dev_hint_tgen;
    /* ---- the MIXTURE line (mixture-line ds 2026-08-26) -------------------
     * @mix_press is `--victim-owner mix`: BOTH alloc generators run in one
     * cell, aimed at the same snoop-filter sets, at a fixed byte ratio.  It
     * implies @dev_press (port 0 is one of the two) and it does NOT replace
     * the host pool -- both are live, so the cell has two commanded rates,
     * two achieved rates, and two arenas.
     *
     * @mix_ratio is r, the DEVICE's share of the delivered bytes.  The RUNG
     * is the HOST half's GiB/s (ds §4.1's ladder, exactly the rungs the pure
     * host line already measured) and @mix_dev_mops is solved from the two by
     * hi_sfb_mix_dev_mops() -- see its note for why the rung is the host
     * half and not the total.
     *
     * @mix_host_lines is the host half's arena, 65536 lines over the whole
     * set-half, which is the pure host line's arena to the line; the device
     * half keeps @arena_lines_want (8192, band K = 0), which is the pure
     * device line's.  Both halves must be the pure lines' generators
     * unchanged or the additive prediction is comparing three experiments.
     *
     * @dev_release is the DEVICE half's release (`cleanevict`), which is NOT
     * what the CSV's press_release column says: ds §7 gives that column to
     * the host half's `victim` and makes the device half implied by
     * owner = mix.  G14 needs the device half's, so it is carried separately
     * rather than overloading @release. */
    int              mix_press;
    double           mix_ratio;
    long             mix_host_lines;
    /* ---- the MIXTURE-RESIDENT line (ds 2026-08-26-sfb-mixture-resident) ---
     * @mix_arm_s / @mix_arms / @narms is the arm ladder, and giving it is
     * what selects this line over the v1 byte-ratio one: @mixres is that
     * choice, resolved once so no other site has to re-derive it.
     *
     * WHAT CHANGES WITH IT.  The device half runs CLOSED-LOOP, so there is no
     * r and no commanded device rate (both are refused); the band is
     * mandatory, so the host pool -- which is enumerated from the same filter
     * the family is solved against -- lands on exactly the family's K sets;
     * and @arena_lines_nr is the `nonres` arm's family, @mix_nonres_mult
     * times the resident one over the SAME band. */
    const char      *mix_arm_s;
    hi_sfb_mix_arm_t mix_arms[HI_SFB_NARMS];
    int              narms;
    int              mixres;
    int              mix_nonres_mult;
    long             arena_lines_nr;
    /* dcoh_geometry's two reference times, and where they were read from.
     * They are INPUTS -- the probe never measures them -- so they are options
     * with this machine's measured defaults, and the source path rides in the
     * manifest so a run says which calibration it was read against. */
    double           t_hit_ns, t_cold_ns;
    const char      *dcoh_geom_src;
    int              dev_release;      /* hi_sfb_release_t, mix only        */
    const char      *mix_anchor_host;  /* ds §4.3's same-day pure-line runs */
    const char      *mix_anchor_dev;
    const char      *press_holder_cpus_s;
    int              phcpu[HI_MAX_CPUS], nphcpu;
    int              p0_poll_cpu;
    int              campaign_quick;   /* manifest + default phase lengths  */
} cfg_t;

/* ------------------------------------------------------------------ */
/* Small local helpers.  now_s/sleepf are local statics exactly as in    */
/* both donors and in hi_interf.c: plat_timer.h carries the TSC path     */
/* only, and these need CLOCK_MONOTONIC.                                 */
/* ------------------------------------------------------------------ */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void sleepf(double s)
{
    struct timespec ts = { (time_t)s, (long)((s - (double)(time_t)s) * 1e9) };
    nanosleep(&ts, NULL);
}

static void utc_now(char *buf, size_t n)
{
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(buf, n, "%Y-%m-%dT%H:%M:%SZ", &tm);
}

/* "256M" / "3G" / "64K" -> bytes; 0 on garbage (donor's parse_size). */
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
        if (*end == 'i' || *end == 'B') end++;    /* "1MiB", "256KB" */
        if (*end && *end != ' ' && *end != '\t') return 0;
    }
    if (errno || v <= 0) return 0;
    return (uint64_t)(v * (double)mult);
}

/* "1 4 unpaced" -> doubles; "unpaced" -> -1 (full throttle).  Donor shape
 * (host_bw_lat_probe.c:186); separators are comma or whitespace.
 * Returns -1 on garbage AND on a list longer than @max: silently truncating
 * a run's configuration is the same defect hi_plan_cells() refuses to commit
 * (hi_plan.h) -- the sweep would run a config nobody asked for and label the
 * result complete. */
static int parse_targets(const char *s, double *out, int max)
{
    int n = 0;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", s ? s : "");
    for (char *tok = strtok(buf, ", \t\n"); tok; tok = strtok(NULL, ", \t\n")) {
        if (n >= max) return -1;                       /* never truncate */
        if (strcmp(tok, "unpaced") == 0) { out[n++] = -1.0; continue; }
        char *end = NULL;
        errno = 0;
        double v = strtod(tok, &end);
        if (errno || end == tok || *end || v < 0.0) return -1;
        out[n++] = v;
    }
    return n;
}

/* "4,5,6-9" -> cpu ids; -1 on garbage (donor's parse_cpulist, with the
 * atoi() calls replaced by checked strtol -- atoi maps garbage to cpu 0).
 * Also -1, never a truncated list, when the input names more than @max cpus:
 * see parse_targets(). */
static int parse_cpulist(const char *line, int *out, int max)
{
    int n = 0;
    char buf[4096];
    snprintf(buf, sizeof(buf), "%s", line ? line : "");
    for (char *tok = strtok(buf, ", \t\n"); tok; tok = strtok(NULL, ", \t\n")) {
        if (n >= max) return -1;                       /* never truncate */
        char *dash = strchr(tok, '-');
        if (dash) {
            char *e0 = NULL, *e1 = NULL;
            long lo = strtol(tok, &e0, 10);
            long hi = strtol(dash + 1, &e1, 10);
            if (e0 != dash || !e1 || *e1) return -1;
            if (lo < 0 || hi < lo || hi - lo + 1 > (long)(max - n)) return -1;
            for (long c = lo; c <= hi; c++) out[n++] = (int)c;
        } else {
            char *e = NULL;
            long c = strtol(tok, &e, 10);
            if (!e || *e || c < 0) return -1;
            out[n++] = (int)c;
        }
    }
    return n;
}

/* "none,unrel_rd,..." -> an hi_group_t bit mask; 0 on an unknown name. */
static uint32_t parse_groups(const char *s)
{
    uint32_t m = 0;
    char buf[512];
    snprintf(buf, sizeof(buf), "%s", s ? s : "");
    for (char *tok = strtok(buf, ", \t\n"); tok; tok = strtok(NULL, ", \t\n")) {
        int hit = 0;
        for (int g = 0; g < HI_NGROUPS; g++) {
            if (strcmp(tok, HI_GROUP_NAMES[g]) == 0) { m |= 1u << g; hit = 1; break; }
        }
        if (!hit) return 0;
    }
    return m;
}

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

/* Unfreeze the global PMON freeze bit on both sockets (MSR 0x2ff0).  The CHA
 * sampler freezes it on stop, and a bit left set makes every LATER tool's
 * uncore reads come back 0 (CLAUDE.md's uncore-PMON-freeze gotcha) -- not
 * just this probe's, anyone's `perf stat -e uncore_cha...` on the box.
 * ALWAYS a real, unconditional WRMSR when it can open the MSR device -- NOT
 * a conditional "clear it if it's set" (donor: host_bw_lat_probe.c:405-410).
 * Both callers therefore gate the call itself, not just its effect: the way
 * IN is PRE.unfreeze_pmon, which main() sets to 0 for a --dry-run argv
 * (never issue the WRMSR on a "just checking the config" run, even as
 * root); the way OUT is `if (cha || imc) unfreeze_pmon();` in `out:` (never
 * issue it on a REFUSED exit that never opened a counter in the first
 * place). */
static void unfreeze_pmon(void)
{
    int fd0, fd32;
    if (open_msr_fd(&fd0, 0) == 0) { pmon_freeze_all(fd0, 0); close(fd0); }
    if (open_msr_fd(&fd32, 32) == 0) { pmon_freeze_all(fd32, 0); close(fd32); }
}

/* Ensure node @node has >= @need_bytes of 2 MiB hugepages free (donor). */
/* Make sure @need_bytes of 2 MiB hugepages are FREE on @node, growing the
 * node's pool if they are not.
 *
 * IT COUNTS FREE PAGES, NOT THE POOL SIZE, and that distinction is the whole
 * function.  nr_hugepages is an ABSOLUTE target, so a caller that allocates in
 * stages -- as this probe does, and as the sfb rows must (the address lists
 * are cut from a pool sized separately from the chase arenas) -- would compute
 * its second target from a pool whose pages are already SPENT.
 *
 * That is exactly what happened on 2026-08-22: the first call raised the pool
 * to 162 for a 260 MiB request, the ring and the two small arenas consumed 130 of
 * them, and the second call for a 512 MiB pool computed 256 + 32 = 288 and set
 * it -- leaving 158 free against the 256 needed.  bw_alloc then fell back to
 * 4 KiB pages, silently, and the run died three lines later with a message
 * about chunk counts that named a symptom and not the cause.
 *
 * With free_hugepages in the arithmetic, every call asks for what it actually
 * needs on top of what is already spoken for.  A kernel that cannot supply the
 * pages (fragmentation) still fails -- it just fails HERE, with the numbers,
 * instead of downstream. */
static void reserve_hugepages(int node, uint64_t need_bytes)
{
    char nr_path[192], free_path[192];
    snprintf(nr_path, sizeof(nr_path),
             "/sys/devices/system/node/node%d/hugepages/hugepages-2048kB/"
             "nr_hugepages", node);
    snprintf(free_path, sizeof(free_path),
             "/sys/devices/system/node/node%d/hugepages/hugepages-2048kB/"
             "free_hugepages", node);
    int cur = -1, freep = -1;
    if (read_sysfs_first_int(nr_path, &cur) != 0 || cur < 0) {
        fprintf(stderr, "[warn] cannot read %s — hugepage state unknown\n",
                nr_path);
        return;
    }
    /* No free_hugepages file (an unusual kernel): fall back to the old
     * pool-size arithmetic rather than guessing, and SAY so -- a staged
     * allocation may then still come up short. */
    if (read_sysfs_first_int(free_path, &freep) != 0 || freep < 0) {
        fprintf(stderr, "[warn] cannot read %s — sizing against the pool "
                "TOTAL, which under-reserves when several buffers are "
                "allocated in stages\n", free_path);
        freep = cur;
    }
    int want = (int)((need_bytes + HI_HP - 1) / HI_HP);
    if (freep >= want) return;                      /* already available */
    int need = cur + (want - freep) + 32;           /* +32 slack, as before */
    FILE *f = fopen(nr_path, "w");
    if (!f) {
        fprintf(stderr, "[warn] cannot write %s (want %d free, have %d free "
                "of %d)\n", nr_path, want, freep, cur);
        return;
    }
    fprintf(f, "%d\n", need);
    fclose(f);
    /* Read BACK: the kernel grants what it can, and a short grant is the
     * difference between a hugepage run and a 4 KiB run. */
    int got = -1, got_free = -1;
    read_sysfs_first_int(nr_path, &got);
    read_sysfs_first_int(free_path, &got_free);
    printf("[hugepages] node%d: %d -> %d x 2MiB (asked %d; %d free, need %d)\n",
           node, cur, got, need, got_free, want);
    if (got_free >= 0 && got_free < want)
        fprintf(stderr, "[warn] node%d has %d free 2 MiB hugepages but %d are "
                "needed — the kernel could not grow the pool (fragmentation?) "
                "and the next allocation will fall back to 4 KiB pages\n",
                node, got_free, want);
}

/* ------------------------------------------------------------------ */
/* The prefetch bracket (CLAUDE.md convention + plat_cpu.h trap (b))    */
/* ------------------------------------------------------------------ */

/* Every participating core -- victim, pressure, interferer -- runs with the
 * HW prefetchers off (MSR 0x1a4 |= 0x2f, never 0xf: bit 5 is the SPR L2 AMP).
 * The saved values are restored from BOTH atexit and the SIGINT/SIGTERM
 * handler, because a machine left with prefetch off outlives the process. */
static int       g_pf_cpu[HI_MAX_CPUS];
static long long g_pf_orig[HI_MAX_CPUS];
static int       g_pf_n;
static long long g_pf_disabled = -1;   /* value the MSR holds while disabled */

/* Disable 0x1a4 on each cpu ONCE.  The dedupe is the whole point and it is
 * not defensive tidiness: plat_cpu_prefetch_disable() returns the value it
 * FOUND (plat_cpu.h), so disabling an already-disabled cpu a second time
 * records `prior | 0x2f` as that cpu's "original".  hi_prefetch_restore_all()
 * walks this table in insertion order, the later entry wins, and the restore
 * writes the disabled value back -- leaving the prefetchers OFF on that core
 * after the process exits and silently corrupting every later measurement on
 * the box.  L0 does the same dedupe for the cpufreq pin
 * (src/platform/plat_cpu.c:145-146). */
static void hi_prefetch_disable_all(const int *cpus, int n)
{
    for (int i = 0; i < n && g_pf_n < HI_MAX_CPUS; i++) {
        int dup = 0;
        for (int k = 0; k < g_pf_n; k++) if (g_pf_cpu[k] == cpus[i]) dup = 1;
        if (dup) continue;
        long long o = plat_cpu_prefetch_disable(cpus[i]);
        if (o < 0) {
            fprintf(stderr, "[warn] prefetch disable failed on cpu %d "
                    "(needs root) — 0x1a4 left at its boot value\n", cpus[i]);
            continue;
        }
        if (g_pf_disabled < 0) g_pf_disabled = o | 0x2f;
        g_pf_cpu[g_pf_n]  = cpus[i];
        g_pf_orig[g_pf_n] = o;
        g_pf_n++;
    }
}

static void hi_prefetch_restore_all(void)
{
    for (int i = 0; i < g_pf_n; i++)
        plat_cpu_prefetch_restore(g_pf_cpu[i], g_pf_orig[i]);
    g_pf_n = 0;
}

static void hi_restore(void)
{
    hi_prefetch_restore_all();
    plat_cpu_freq_restore_all();
    /* Idempotent, and a no-op when --pin-uncore 0 never pinned: an uncore
     * left at a fixed 2.3 GHz is not a correctness bug for THIS run, but the
     * next run that assumes DVFS is live reads the wrong baseline. */
    plat_uncore_restore_all();
}

static void hi_restore_sig(int sig)
{
    hi_restore();
    /* _exit() skips stdio flushing, so up to one stdio buffer of already-
     * written result.csv rows would be lost on a Ctrl-C.  raw/cell.*.log is
     * flushed per cell and carries the same numbers, so this is recoverable
     * rather than true data loss -- but flushing here makes it a non-issue.
     * fflush() is not on the POSIX async-signal-safe list; the trade is
     * deliberate, because the alternative (exit(), which runs atexit and the
     * whole stdio teardown) is strictly less safe, and the restore work that
     * must not be skipped has already happened on the line above. */
    fflush(NULL);
    _exit(128 + sig);
}

/* ------------------------------------------------------------------ */
/* Victim progress (ds §3): release-store here, acquire-load in the pool */
/* ------------------------------------------------------------------ */

/* NEVER published above extent_blocks.  hi_window_pick_behind() draws
 * strictly below cur*HI_LINES_PER_BLOCK, so cur == extent_blocks is the
 * largest legal value and means "the victim consumed the whole extent"
 * (hi_interf.h).  The pool clamps an out-of-extent draw silently -- it would
 * show up as inflated `skipped`, not as a crash -- so the discipline has to
 * live on this side. */
static _Atomic uint64_t g_cur_block;
/* PORT 0's OWN CURSOR (ds §3.3, v2).  `fwd.dev`'s pressure holder pool needs
 * to know how far the DEVICE has walked its arena, and that is a different
 * walk from the probe's -- a second block counter, published by the same
 * poller thread, read by a second hi_interf pool. */
static _Atomic uint64_t g_cur0_block;

static void cur_publish(uint64_t b)
{
    atomic_store_explicit(&g_cur_block, b, memory_order_release);
}

/* ------------------------------------------------------------------ */
/* Distribution helper                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    /* p25/p75 joined p50/p95/p99 for schema 3 (ds 2026-08-21 §6): the GDir
     * figures draw SAMPLE-LEVEL p25/p75 whiskers, not a cross-rep spread
     * (path2 §13's lesson), so the quantiles have to come out of the same
     * single sort of the same pass. */
    double   p25, p50, p75, p95, p99, mean;
    uint64_t n;
} hi_dist_t;

/* The cell identity hi_dist() prefixes onto every sample record. One string,
 * set once per cell, because the three passes must agree on which cell they
 * belong to and threading it through four call sites would not. */
static char g_hi_cell_label[160] = "cell=?";

/* Per-hop ns from raw per-sample TSC ticks.  Quantiles and mean both come
 * from L0 (plat_stats): the repo has a standing rule against a hand-rolled
 * percentile, and plat_dist_q_u64 sorts ONE copy for all three quantiles. */
static void hi_dist(const uint64_t *ticks, uint64_t n, unsigned hops,
                    hi_dist_t *o, const char *pass)
{
    memset(o, 0, sizeof(*o));
    o->n = n;
    if (!n || !hops) return;
    /* NAME THE PASS BEFORE SUMMARISING. All three passes of a cell go through
     * this one function, so without the pass name their sample records are
     * three consecutive anonymous entries in raw_data/samples.txt. The label
     * is appended to whatever the cell set, so the cell identity survives. */
    plat_samples_label("%s pass=%s hops=%u", g_hi_cell_label, pass, hops);
    double q[5] = { 0.25, 0.50, 0.75, 0.95, 0.99 }, qt[5];
    plat_dist_q_u64(ticks, n, q, qt, 5);
    plat_dist_t d;
    plat_dist_u64(ticks, n, &d);
    o->p25  = host_tsc_to_ns(qt[0]) / (double)hops;
    o->p50  = host_tsc_to_ns(qt[1]) / (double)hops;
    o->p75  = host_tsc_to_ns(qt[2]) / (double)hops;
    o->p95  = host_tsc_to_ns(qt[3]) / (double)hops;
    o->p99  = host_tsc_to_ns(qt[4]) / (double)hops;
    o->mean = host_tsc_to_ns(d.mean) / (double)hops;
}

/* The device rows' twin: samples are PICOSECONDS per op (hi_dev.h: a merged
 * BSTAT window's cycles / its port-1 ops), one "hop" each.  The label says
 * `domain=ps` so extract_sfb.py converts with /1000 and not with tsc_per_ns. */
static void hi_dist_ps(const uint64_t *ps, uint64_t n, hi_dist_t *o, const char *pass)
{
    memset(o, 0, sizeof(*o));
    o->n = n;
    if (!n) return;
    plat_samples_label("%s pass=%s hops=1 domain=ps", g_hi_cell_label, pass);
    double q[5] = { 0.25, 0.50, 0.75, 0.95, 0.99 }, qt[5];
    plat_dist_q_u64(ps, n, q, qt, 5);
    plat_dist_t d;
    plat_dist_u64(ps, n, &d);
    o->p25 = qt[0] / 1000.0; o->p50 = qt[1] / 1000.0; o->p75 = qt[2] / 1000.0;
    o->p95 = qt[3] / 1000.0; o->p99 = qt[4] / 1000.0; o->mean = d.mean / 1000.0;
}

/* ------------------------------------------------------------------ */
/* s1 pressure workers (donor: hbl_ctl_t / hbl_worker_fn / hbl_release  */
/* / hbl_park / hbl_quit, host_hdm_bw_lat_probe.c:520-684)              */
/* ------------------------------------------------------------------ */

typedef struct {
    volatile uint64_t go;
    char pad0[64 - sizeof(uint64_t)];
    volatile uint64_t stop;
    char pad1[64 - sizeof(uint64_t)];
    volatile uint64_t start_ns;
    char pad2[64 - sizeof(uint64_t)];
    volatile uint64_t period_ns;
    char pad3[64 - sizeof(uint64_t)];
    volatile uint64_t chunk_id;
    char pad4[64 - sizeof(uint64_t)];
    volatile uint64_t nworkers;
    char pad5[64 - sizeof(uint64_t)];
} __attribute__((aligned(64))) hip_ctl_t;

typedef struct {
    hip_ctl_t        *ctl;
    const char       *stripe;
    uint64_t          stripe_bytes;
    uint64_t          chunk_bytes;
    int               cpu;
    pthread_t         thr;
    volatile int      ready;
    volatile int      pin_err;       /* plat_cpu_pin_and_ramp returned 0     */
    volatile int      parked;
    volatile uint64_t lines;
    /* ---- GDir `shared` mode (ds 2026-08-21 §2.3), all zero on `unrel` ----
     * The pool stops streaming `stripe` and instead sweeps ONE block of the
     * probe's own extent, a fixed `wa` blocks ahead of the probe's published
     * cur_block.  hi_press.h owns the two properties that makes honest: the
     * address stream is a bijection onto the block's lines (no line twice,
     * so no self-hit inflates the x axis) and any prefix of it is scattered
     * over the block (so a paced sweeper's partial coverage is an unbiased
     * sample of what the probe will read). */
    int               shared;        /* 1 = sweep the extent, 0 = stream    */
    int               wr;            /* 1 = RFO at +HI_STORE_OFF, 0 = load  */
    char             *ext_base;
    uint64_t          ext_blocks;
    uint64_t          wa;            /* the FIXED lead, in blocks           */
    const _Atomic uint64_t *cur_block;
    int               tid, nthreads;
    uint64_t         *bm;            /* HI_PRESS_BM_WORDS, this thread only  */
    uint64_t          my_lines;      /* this thread's share of one block     */
    _Atomic uint32_t *cov;           /* per-block covered lines, pool-wide   */
    long long         cur_target;    /* block being swept, -1 = none         */
    uint64_t          k;             /* steps into the current block         */
    /* ---- LIST MODE (ldir_sf_busy `alloc` pressure, ds §3.4) ------------- *
     * The cold-read pool stops streaming a contiguous stripe and walks a
     * SLICE OF AN ADDRESS LIST instead -- lines picked so they all home to
     * one CHA and land in one half of its snoop-filter sets.  Same loop, same
     * pacing, same line count on the x axis; only the addresses change.
     *
     * @flush is ds §12's BOUNDED FOOTPRINT: the worker CLFLUSHes each line
     * immediately after touching it, so the SF entry it just inserted is
     * released at once and the pool's resident footprint is the few lines in
     * flight rather than its whole arena.  That is what makes `alloc`
     * pressure legal INSIDE the probe's own sets -- without it the sets fill
     * to 25 ways in microseconds and the holder's lines are the victims,
     * which is an eviction experiment and not this one. */
    volatile uint64_t *const *list;  /* this worker's slice; NULL = stream   */
    uint64_t          list_lines;    /* its length                           */
    uint64_t          list_pos;      /* its cursor                           */
    int               flush;
    volatile uint64_t dup_lines;     /* at-most-once violations (must be 0)  */
    volatile uint64_t done_block;    /* highest block this thread retired    */
    /* ---- THIS WORKER'S OWN SINK, and it must never be shared -------------
     * The loop has to CONSUME each line it loads or the compiler deletes the
     * load.  It used to accumulate into ONE file-scope global, which meant
     * every core in the pool did a read-modify-write on ONE cache line, once
     * per line swept: at 2.5 GiB/s that is 42 M coherence transactions per
     * second aimed at whatever CHA that global happens to home on.
     *
     * MEASURED, 2026-08-27 (mixture-resident smoke, mixressmoke_20260827_0646):
     * CHA X carried 55.8 M inserts/s -- the pool doing its job -- while CHA Y,
     * the CONTROL slice that must stay quiet, carried 34.1 M/s against the
     * pure alloc.host line's 3.0 M/s at the same rung on the same row.  The
     * only difference was which CHA the global landed on after a rebuild.  It
     * could as easily have landed on CHA X, where it would have inflated the
     * PRIMARY signal and nothing would have flagged it.
     *
     * The struct is already 64-B aligned and one worker is one core, so a
     * per-worker sink shares no line with anything. */
    volatile uint64_t sink;
} __attribute__((aligned(64))) hip_worker_t;

/* Lines per thread per pacing wave in `shared` mode.  16 lines = 1 KiB, far
 * below the 64 KiB --chunk-bytes the streaming mode uses, and the reason is
 * the rate: `shared`'s whole ladder lives under ~0.6 GiB/s (the probe's own
 * extent rate), and at 0.05 GiB/s a 64 KiB chunk on four workers would be one
 * burst every 5 ms -- a burst that arrives too rarely for a p50 to meet, which
 * is the granularity trap path1 v2 walked into.  16 lines makes it ~75 us. */
#define HI_PRESS_SHARED_CHUNK_LINES 16ull

/* THE sfb POOLS' BURST SIZE, and it is not --chunk-bytes.
 *
 * The wave is the pacing unit, so the chunk sets the BURST at a fixed rate.
 * At the default 64 KiB chunk, 16 cold-read workers deliver 1 MiB every
 * ~500 us at the 2 GiB/s rung -- a burst that arrives so rarely that a probe's
 * p50 never meets it, and only its mean and p95 move.  That is the granularity
 * trap path1 v2 walked into (project memory: interferer wave-granularity), and
 * it matters MORE here: the whole experiment is about a snoop filter being
 * CONTINUOUSLY busy, and a duty cycle of a few percent is not busy.
 *
 * 16 lines (1 KiB) per cold-read worker makes it ~7.6 us at the same rung;
 * 64 lines (4 KiB) per pair consumer makes it ~3.3 us at 10 GiB/s and still
 * divides the 1024-line pair buffer 16 ways, so the handshake is not the
 * bottleneck either.  Both are BURST knobs at a fixed rate -- runs are
 * comparable only at equal values, so they are constants and not options. */
#define HI_SFB_ALLOC_CHUNK_LINES 16ull
#define HI_SFB_PAIR_CHUNK_LINES  64ull
/* Entries per BLOCK of a device arena's cursor (ds §3.3).  Only `fwd.dev` uses
 * it: port 0 publishes fires / this, and the pressure holder writes the blocks
 * ahead of that.  1024 makes the 2^13-line arena 8 blocks, the same count the
 * probe's ring has, so Wa = 2 means the same lead there as here. */
#define HI_SFB_ARENA_BLOCK       1024ull
/* The largest set count this file will allocate a histogram for.  This part
 * has 2048 (PA[16:6]); the cap is a guard against a map whose set range was
 * mis-fitted, not a limit anyone should hit. */
#define HI_SFB_MAX_SETS          65536u

/* WHICH FROZEN HEADER THIS RUN EMITS.  Schema 6 is schema 5 plus the pin
 * construction's five columns (ds §14.8), so a run WITHOUT a pin pool must
 * still emit schema 5 -- byte for byte what every v2 line emitted -- or the
 * whole campaign would re-key on five columns none of its cells measured.
 * One macro, used by all three header sites and matched by the row emitter's
 * schema_version. */
#define SFB_CSV_HEADER(c) ((c)->mixres    ? HI_CSV9_HEADER \
                         : (c)->mix_press ? HI_CSV8_HEADER \
                         : (c)->clst      ? HI_CSV7_HEADER \
                         : (c)->pin_ways > 0 ? HI_CSV6_HEADER : HI_CSV5_HEADER)

static volatile uint64_t g_hip_sink;

static uint64_t hip_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* Retire the block this worker was sweeping: publish how many DISTINCT lines
 * of it this thread touched, then clear the bitmap for the next block.
 *
 * The per-thread bitmaps are never shared -- ds §4 asks for an OR across
 * threads, and the OR of disjoint stripes is the sum, so each thread folds
 * its own popcount into the pool-wide per-block counter instead.  A shared
 * bitmap would put four writers on the same 4 KiB and false-share the very
 * quantity the cell is measuring. */
static void hip_retire_block(hip_worker_t *w)
{
    if (w->cur_target < 0) return;
    uint64_t c = hi_press_bm_count(w->bm);
    if (w->cov && (uint64_t)w->cur_target < w->ext_blocks)
        atomic_fetch_add_explicit(&w->cov[w->cur_target], (uint32_t)c,
                                  memory_order_relaxed);
    /* done_block is what the probe's G2 check reads: the block this thread is
     * already past.  Published AFTER cov, so a probe that sees done_block==N
     * also sees N's coverage. */
    w->done_block = (uint64_t)w->cur_target;
    hi_press_bm_clear(w->bm);
    w->cur_target = -1;
    w->k          = 0;
}

/* One chunk of the `shared` sweep.  Returns the number of lines touched --
 * 0 means "this thread has finished its share of the target block and is
 * waiting for the probe to move", which is what happens at and above the
 * ceiling and is NOT an error. */
static uint64_t hip_shared_chunk(hip_worker_t *w)
{
    uint64_t cur = atomic_load_explicit(w->cur_block, memory_order_acquire);
    long long t  = hi_press_target_block(cur, w->wa, w->ext_blocks);
    if (t < 0) { hip_retire_block(w); return 0; }
    if (t != w->cur_target) { hip_retire_block(w); w->cur_target = t; w->k = 0; }

    uint64_t did = 0;
    char *blk = w->ext_base + (uint64_t)t * HI_BLOCK_BYTES;
    for (uint64_t i = 0; i < HI_PRESS_SHARED_CHUNK_LINES; i++) {
        if (w->k >= w->my_lines) break;             /* block done: idle */
        uint64_t line = hi_press_line_at(w->k, w->tid, w->nthreads);
        w->k++;
        if (hi_press_bm_set(w->bm, line)) w->dup_lines++;
        char *a = blk + line * HI_LINE;
        if (w->wr) {
            /* +HI_STORE_OFF, NEVER offset 0: offset 0 is the probe's chase
             * pointer and a store there breaks the chain and walks the probe
             * into garbage.  Hardest invariant in the experiment (ds §7.8). */
            volatile unsigned char *q = (volatile unsigned char *)(a + HI_STORE_OFF);
            *q = (unsigned char)(*q + 1u);
        } else {
            w->sink += *(volatile uint64_t *)a;
        }
        did++;
    }
    w->lines += did;
    return did;
}

/* The donor's kernel verbatim: 8 accumulator chains, two 32 B loads per line,
 * chunked by --chunk-bytes, then a global WAVE deadline (the wave, not the
 * chunk, is the delivery unit -- a per-chunk deadline serializes the pool to
 * one chunk per period).  AVX2 is scoped to this one function exactly as in
 * the donor; the --dry-run smoke never reaches it. */
#pragma GCC push_options
#pragma GCC target("avx2")
static void *hip_worker_fn(void *argp)
{
    hip_worker_t *w = argp;
    /* plat_cpu_pin_and_ramp returns 0 when PINNING FAILED (plat_cpu.h:125-128).
     * An unpinned pressure worker floats across sockets and puts its load on
     * the wrong memory, so this is fatal, not cosmetic -- record it and let
     * the ready-wait in main turn it into a REFUSED. */
    w->pin_err = (plat_cpu_pin_and_ramp(w->cpu) == 0);
    w->ready = 1;

    __m256i acc[8];
    for (int i = 0; i < 8; i++) acc[i] = _mm256_setzero_si256();

    uint64_t pos = 0;
    uint64_t chunk_lines = w->chunk_bytes / HI_LINE;

    for (;;) {
        while (!w->ctl->go) {
            /* Retire the in-flight block BEFORE parking: its coverage is real
             * and the probe may still walk into it. */
            if (w->shared && w->cur_target >= 0) hip_retire_block(w);
            w->parked = 1;
            if (w->ctl->stop) goto out;
            _mm_pause();
        }
        w->parked = 0;

        /* ldir_sf_busy (ds §3.4): the `alloc` pressure walks an address LIST
         * aimed at one CHA.  Scalar, not the AVX kernel below: one 8-byte
         * load per line is what makes the line MISS and allocate, which is
         * the whole action being generated -- the vector kernel's four loads
         * per line would be four hits on three of them and would not change
         * the SF traffic, only the instruction count.  The optional CLFLUSH
         * is the bounded-footprint release (see hip_worker_t.flush). */
        if (w->list) {
            uint64_t my   = __atomic_fetch_add(&w->ctl->chunk_id, 1,
                                               __ATOMIC_RELAXED);
            uint64_t wave = my / w->ctl->nworkers;
            uint64_t dl   = w->ctl->start_ns + wave * w->ctl->period_ns;
            uint64_t did  = 0;
            for (uint64_t i = 0; i < chunk_lines; i++) {
                char *a = (char *)(uintptr_t)w->list[w->list_pos];
                if (++w->list_pos >= w->list_lines) w->list_pos = 0;
                if (w->wr) {
                    /* +HI_STORE_OFF only, by the same rule as everywhere
                     * else: the arena and the probe's ring are cut from the
                     * SAME hugepages and differ only in a set-index bit, so
                     * a store at offset 0 of a MIS-BUILT list would land on a
                     * chase pointer. */
                    volatile unsigned char *q =
                        (volatile unsigned char *)(a + HI_STORE_OFF);
                    *q = (unsigned char)(*q + 1u);
                } else {
                    w->sink += *(volatile uint64_t *)a;
                }
                if (w->flush) hi_flush_line(a);
                did++;
            }
            if (w->flush) _mm_sfence();
            w->lines += did;
            uint64_t period_l = w->ctl->period_ns;
            if (period_l) {
                uint64_t now = hip_now_ns();
                while (now < dl) {
                    if (!w->ctl->go) break;
                    if (dl - now > 200000ULL) {
                        struct timespec ts = { 0, (long)(dl - now - 50000ULL) };
                        nanosleep(&ts, NULL);
                    } else {
                        _mm_pause();
                    }
                    now = hip_now_ns();
                }
            }
            continue;
        }

        /* GDir `shared` (ds 2026-08-21 §2.3): sweep the probe's own extent
         * instead of this worker's stripe.  A chunk that touched nothing means
         * the target block is fully swept and the probe has not moved yet --
         * do NOT take a wave slot for it, or the pool would race its own
         * pacing forward through an idle stretch. */
        if (w->shared) {
            if (hip_shared_chunk(w) == 0) { _mm_pause(); continue; }
            uint64_t my_s   = __atomic_fetch_add(&w->ctl->chunk_id, 1,
                                                 __ATOMIC_RELAXED);
            uint64_t wave_s = my_s / w->ctl->nworkers;
            uint64_t dl_s   = w->ctl->start_ns + wave_s * w->ctl->period_ns;
            uint64_t period_s = w->ctl->period_ns;
            if (period_s) {
                uint64_t now = hip_now_ns();
                while (now < dl_s) {
                    if (!w->ctl->go) break;
                    if (dl_s - now > 200000ULL) {
                        struct timespec ts = { 0, (long)(dl_s - now - 50000ULL) };
                        nanosleep(&ts, NULL);
                    } else {
                        _mm_pause();
                    }
                    now = hip_now_ns();
                }
            }
            continue;
        }

        /* NO STRIPE AND NO LIST: nothing this worker can legally touch.  It
         * happens only if a future caller releases an sfb pool without
         * publishing its list first, and parking is the safe answer -- the
         * alternative is a NULL dereference inside a released pressure pool,
         * which would take the probe's whole run with it. */
        if (!w->stripe) { _mm_pause(); continue; }

        uint64_t my = __atomic_fetch_add(&w->ctl->chunk_id, 1, __ATOMIC_RELAXED);
        uint64_t wave = my / w->ctl->nworkers;
        uint64_t dl = w->ctl->start_ns + wave * w->ctl->period_ns;

        const char *c = w->stripe + pos;
        uint64_t did = 0;
        /* GDir `unrel` + --press-op wr (ds 2026-08-21 §11.2): the STRUCTURAL
         * load's write control.  One 8-byte store per line at +HI_STORE_OFF,
         * which is an RFO plus an eventual writeback -- so the same line count
         * costs the iMC about twice the traffic a read does.  THE X AXIS STAYS
         * LINES x 64 B in both modes, so the read and write curves are
         * comparable in issue volume, not in memory bytes; without this
         * control "same-address" and "writes are simply expensive" cannot be
         * told apart, which is why ds §11.2 asks for it.
         *
         * Not the AVX kernel: a 32-byte vector store is still a partial line
         * and still takes the RFO, and going through the same scalar shape as
         * the shared sweeper keeps the two ops comparable across modes. */
        if (w->wr) {
            for (uint64_t i = 0; i < chunk_lines; i++) {
                volatile uint64_t *q =
                    (volatile uint64_t *)(c + i * HI_LINE + HI_STORE_OFF);
                *q = *q + 1u;
                did++;
            }
            w->lines += did;
            goto paced;
        }
        for (uint64_t i = 0; i + 4 <= chunk_lines; i += 4) {
            const __m256i *v = (const __m256i *)(c + i * HI_LINE);
            acc[0] = _mm256_add_epi64(acc[0], _mm256_load_si256(v + 0));
            acc[1] = _mm256_add_epi64(acc[1], _mm256_load_si256(v + 1));
            acc[2] = _mm256_add_epi64(acc[2], _mm256_load_si256(v + 2));
            acc[3] = _mm256_add_epi64(acc[3], _mm256_load_si256(v + 3));
            acc[4] = _mm256_add_epi64(acc[4], _mm256_load_si256(v + 4));
            acc[5] = _mm256_add_epi64(acc[5], _mm256_load_si256(v + 5));
            acc[6] = _mm256_add_epi64(acc[6], _mm256_load_si256(v + 6));
            acc[7] = _mm256_add_epi64(acc[7], _mm256_load_si256(v + 7));
            did += 4;
        }
        w->lines += did;

paced:
        pos += w->chunk_bytes;
        if (pos >= w->stripe_bytes) pos = 0;

        uint64_t period = w->ctl->period_ns;
        if (period) {
            uint64_t now = hip_now_ns();
            while (now < dl) {
                if (!w->ctl->go) break;
                if (dl - now > 200000ULL) {
                    struct timespec ts = { 0, (long)(dl - now - 50000ULL) };
                    nanosleep(&ts, NULL);
                    now = hip_now_ns();
                } else {
                    _mm_pause();
                    now = hip_now_ns();
                }
            }
        }
    }
out:
    for (int i = 1; i < 8; i++) acc[0] = _mm256_add_epi64(acc[0], acc[i]);
    g_hip_sink = (uint64_t)_mm256_extract_epi64(acc[0], 0)
               + (uint64_t)_mm256_extract_epi64(acc[0], 1)
               + (uint64_t)_mm256_extract_epi64(acc[0], 2)
               + (uint64_t)_mm256_extract_epi64(acc[0], 3);
    return NULL;
}
#pragma GCC pop_options

static uint64_t hip_lines_sum(hip_worker_t *ws, int n)
{
    uint64_t s = 0;
    for (int i = 0; i < n; i++) s += ws[i].lines;
    return s;
}

static uint64_t hip_dup_sum(const hip_worker_t *ws, int n)
{
    uint64_t s = 0;
    for (int i = 0; i < n; i++) s += ws[i].dup_lines;
    return s;
}

/* The block index EVERY `shared` worker is already past -- the MIN, for the
 * same reason hi_interf_done_block_now() takes one: the fastest sweeper says
 * nothing about whether the block the probe is entering was finished.  Returns
 * ext_blocks (i.e. "everything") for a non-shared pool, which reads as "never
 * late" and is the right answer for the streaming mode. */
static uint64_t hip_done_block_now(const hip_worker_t *ws, int n)
{
    uint64_t m = UINT64_MAX;
    if (n <= 0 || !ws || !ws[0].shared) return UINT64_MAX;
    for (int i = 0; i < n; i++) {
        uint64_t d = ws[i].done_block;
        if (d < m) m = d;
    }
    return m;
}

static void hip_release(hip_ctl_t *ctl, int n, double target_gib_s,
                        uint64_t chunk_bytes)
{
    if (n <= 0) return;
    if (target_gib_s < 0.0) {
        ctl->period_ns = 0;                       /* unpaced: full throttle  */
    } else if (target_gib_s == 0.0) {
        return;                                   /* stays parked            */
    } else {
        double bps = target_gib_s * (double)(1ULL << 30);
        ctl->period_ns = (uint64_t)((double)chunk_bytes * (double)n * 1e9 / bps);
        if (ctl->period_ns < 1) ctl->period_ns = 1;
    }
    ctl->start_ns = hip_now_ns();
    __atomic_store_n(&ctl->chunk_id, 0, __ATOMIC_RELAXED);
    ctl->go = 1;
}

static int hip_park(hip_ctl_t *ctl, hip_worker_t *ws, int n)
{
    if (n <= 0) return 0;
    ctl->go = 0;
    double t0 = now_s();
    for (;;) {
        int all = 1;
        for (int i = 0; i < n; i++) if (!ws[i].parked) { all = 0; break; }
        if (all) return 0;
        if (now_s() - t0 > 5.0) {
            fprintf(stderr, "[pressure] park timeout\n");
            return -1;
        }
        sleepf(0.001);
    }
}

/* go=0 FIRST, then stop=1: a worker only tests stop from its park spin, so
 * setting stop while go==1 leaves it chunking forever and the join hangs
 * (donor hbl_quit; the same ordering is hi_interf.h invariant 2). */
static void hip_quit(hip_ctl_t *ctl, hip_worker_t *ws, int n)
{
    if (n <= 0) return;
    ctl->go = 0;
    ctl->stop = 1;
    for (int i = 0; i < n; i++) pthread_join(ws[i].thr, NULL);
}

/* ------------------------------------------------------------------ */
/* The victim thread                                                   */
/* ------------------------------------------------------------------ */

typedef enum {
    HI_V_IDLE = 0,
    HI_V_RING,      /* solo_before / recovery_after, on the ring           */
    HI_V_RESET,     /* rebuild + flush the extent, ds §3                   */
    HI_V_WALK,      /* the co-run single-pass walk                         */
    HI_V_LIST_WALK, /* the co-run WRAPPING walk over an address list (sfb) */
    HI_V_LIST_RESET /* rebuild the list ring's chain, then flush it (sfb)  */
} hi_vmode_t;

typedef struct {
    int              cpu;
    /* arenas */
    void *const     *ring;
    uint64_t         ring_slots;
    char            *ext;
    size_t           ext_bytes;
    uint64_t         ext_blocks;
    unsigned         hops;
    /* --probe-op write (E8a).  The timed unit stops being `hops` dependent
     * loads and becomes ONE store + MFENCE against the line the holder pool
     * holds M -- i.e. an RFO that has to pull the line out of another core.
     * The store lands at +HI_STORE_OFF, never at offset 0, because offset 0
     * is the chase chain's next pointer and writing it breaks the ring (the
     * hardest invariant in this experiment, hi_chain.h).  The chain pointer is
     * read AFTER the store, un-timed: by then this core owns the line, so that
     * load is an L1 hit and costs nothing.  Ordering matters and is the
     * construction, not a style choice -- reading first would fetch the line
     * Shared and the store would only measure an upgrade. */
    int              wr;
    /* sample storage, owned by main and sized from the extent */
    uint64_t        *ticks;
    uint32_t        *blk;
    uint64_t         nmax;
    /* command, written by main before the go edge */
    volatile int     mode;
    volatile int     go, done, quit, ready;
    volatile int     drop_block0;    /* ahead cells: block 0 is never swept */
    double           t_cmd;          /* main's clock at the go edge         */
    double           dur_s;          /* RING: seconds                       */
    double           warmup_s, window_s;
    uint64_t         seed;
    /* results */
    volatile uint64_t nsamp;
    uint64_t         ndrop;
    uint64_t         final_block;
    uint64_t         lines_walked;
    uint64_t         ring_k;         /* ring start-slot counter, persistent */
    /* ---- the sfb LIST WALK (ds 2026-08-21-ldir-sf-busy §3.2) ---------- *
     * The probe's extent is a WRAPPING list of lines picked by CHA slice, so
     * the block a sample is in cannot be derived from its address the way it
     * can for a contiguous extent.  It is COUNTED instead: after `consumed`
     * hops the walker is inside block consumed / list_block, which is exact
     * because hi_chain_build_list() never lets a permutation leave its block
     * (tests/unit/hi_chain_list_test.c pins it).  The cursor published from
     * that count is MONOTONE across laps; only the address lookup takes it
     * modulo the block count. */
    volatile uint64_t *const *list;  /* the ring, in list order; NULL = none */
    uint64_t         list_lines, list_block;
    uint64_t        *list_head;      /* the chain head, refreshed per cell   */
    /* path1 v3 gate G2 (ds §5).  The holder pool for THIS cell, or NULL.
     * The probe checks, at every block boundary it crosses, that the pool has
     * already finished sweeping the block it is about to enter -- see
     * hi_interf_done_block_now() for why the pool's own `overruns` cannot
     * answer that question.  Set before the WALK command and cleared after. */
    const hi_interf_pool_t *holder;
    uint64_t         late_blocks;
    /* GDir gate G2 (ds 2026-08-21 §4), the same check against the PRESSURE
     * pool when it runs in `shared` mode: at every block boundary, has the
     * sweeper already retired the block being entered?  With a fixed Wa-block
     * lead it cannot be late unless the pool stalled -- which is exactly the
     * failure worth a counter.  NULL / 0 on every other row and mode. */
    hip_worker_t    *press_ws;
    int              press_n;
    uint64_t         press_late_blocks;
    int              exhausted;
    int              buf_full;
    uint64_t         ramp_floor_ticks;
    volatile int     pin_err;        /* pin_and_ramp returned 0 -> unpinned  */
    uint64_t        *head;           /* chain head, refreshed by a RESET    */
    pthread_t        thr;
} hi_victim_t;

static hi_victim_t g_victim;
static hi_dev_t    g_dev;       /* the device rows' probe actor (hi_dev.h) */
/* G1's device form: iMC read CAS per holder-swept line at the zero-load
 * anchor; ~1.7 when the device took the forward, ~2.7 when it read DRAM
 * after a writeback (device_bw_lat_probe.c, d1_interD, 2026-08-20). */
#define HI_SFB_DEV_CAS_PER_SWEPT_MAX 2.2

/* ds §3's per-cell extent reset protocol, run ON THE VICTIM THREAD:
 *   1. rebuild the whole chain with a fresh seed -- every line takes a LOCAL
 *      store, so it ends M in this core's cache, and the rebuild IS the
 *      construction (there is no separate construction-time eviction pass);
 *   2. clflush the whole extent -- the WbM writes the directory back to I and
 *      invalidates every leftover s0 copy from the previous ahead cell;
 *   3. sfence + settle.
 * One protocol, three problems: dir reset, ahead pollution, construction. */
static void hi_extent_reset(char *ext, size_t bytes, uint64_t seed,
                            uint64_t **head)
{
    *head = hi_chain_build(ext, bytes, seed);
    for (size_t off = 0; off < bytes; off += HI_LINE)
        hi_flush_line(ext + off);
    _mm_sfence();
    usleep(50 * 1000);
}

/* One time-bounded pass over the solo ring.  Sample k starts at slot
 * k*HI_START_STRIDE mod n (donor) so the samples spread over the ring
 * instead of re-walking one L1-resident cycle. */
static void hi_ring_pass(hi_victim_t *v, double seconds)
{
    double   t_end = v->t_cmd + seconds;
    uint64_t n = 0;
    v->buf_full = 0;
    while (now_s() < t_end) {
        if (n >= v->nmax) { v->buf_full = 1; break; }
        host_op_result_t r;
        uint64_t s = (v->ring_k * HI_START_STRIDE) & (v->ring_slots - 1);
        host_load_chase(&v->ring[s], v->hops, &r);
        v->ticks[n] = r.latency_ticks;
        v->blk[n]   = 0;
        n++;
        v->ring_k++;
        v->nsamp = n;
    }
    v->nsamp = n;
}

/* The co-run walk (ds §3).  One rdtscp sample per --hops dependent loads,
 * each tagged with the block it STARTED in; the block of the NEXT unread
 * line is published as cur_block after every sample, so every block strictly
 * below it is fully consumed (exactly what the behind window needs) and the
 * block the victim is inside is excluded from both windows.
 *
 * Samples taken in the first warmup_s seconds are counted in dropped_samples
 * and NOT stored.  ahead_* cells additionally drop block 0, which the sweeper
 * never touches (it starts at block 1).
 *
 * A single-pass chain can run out: the last line holds 0, so the walk stops
 * one sample short of the end and sets `exhausted` (HI_GATE_EXHAUSTED). */
static void hi_walk_pass(hi_victim_t *v)
{
    const uint64_t total_lines = (uint64_t)(v->ext_bytes / HI_LINE);
    const double   tw0 = v->t_cmd + v->warmup_s;
    const double   tw1 = tw0 + v->window_s;

    uint64_t *p = v->head;
    uint64_t  consumed = 0, n = 0, ndrop = 0, cur = 0;

    v->exhausted         = 0;
    v->buf_full          = 0;
    v->late_blocks       = 0;
    v->press_late_blocks = 0;
    cur_publish(0);

    for (;;) {
        double t = now_s();
        if (t >= tw1) break;
        if (!p) { v->exhausted = 1; break; }
        if (consumed + v->hops > total_lines) { v->exhausted = 1; break; }

        uint64_t b = (uint64_t)((char *)p - v->ext) / HI_BLOCK_BYTES;

        host_op_result_t r;
        if (v->wr) {
            /* hops is forced to 1 for a write probe (main refuses anything
             * else), so one sample is one store. */
            host_store_cacheable((volatile uint64_t *)((char *)p + HI_STORE_OFF),
                                 (uint64_t)n + 1u, &r);
            consumed += 1;
            p = (uint64_t *)(uintptr_t)*p;      /* free: we own the line now */
        } else {
            host_load_chase((void *const *)p, v->hops, &r);
            consumed += v->hops;
            p = (uint64_t *)(uintptr_t)r.value_observed;
        }

        if (p) {
            uint64_t nb = (uint64_t)((char *)p - v->ext) / HI_BLOCK_BYTES;
            if (nb != cur) {
                cur = nb;
                cur_publish(cur);
                /* ds §5 G2.  Costs nsweep aligned loads per BLOCK -- one per
                 * 32768 lines, i.e. per ~64 samples at 512 hops -- so it is
                 * inside the measured walk but not inside the measurement. */
                if (v->holder && hi_interf_done_block_now(v->holder) < cur)
                    v->late_blocks++;
                if (v->press_ws
                    && hip_done_block_now(v->press_ws, v->press_n) < cur)
                    v->press_late_blocks++;
            }
        }

        if (t < tw0)                        { ndrop++; continue; }
        if (v->drop_block0 && b == 0)       { ndrop++; continue; }
        if (n >= v->nmax)                   { v->buf_full = 1; break; }
        v->ticks[n] = r.latency_ticks;
        v->blk[n]   = (uint32_t)b;
        n++;
        v->nsamp = n;
    }

    if (v->exhausted) {
        /* The victim consumed the whole extent: extent_blocks is the correct
         * "finished" value and the largest the pool may ever see. */
        cur = v->ext_blocks;
        cur_publish(cur);
    }
    v->nsamp        = n;
    v->ndrop        = ndrop;
    v->final_block  = cur;
    v->lines_walked = consumed;
    /* NOT reset here: hi_walk_pass zeroes it at entry (below) so a caller
     * reads exactly this pass's count. */
}

/* ds 2026-08-21-ldir-sf-busy §3.2's per-cell reset for a LIST ring, run on
 * the victim thread.  Same three jobs as hi_extent_reset(): rebuild the chain
 * with a fresh seed (the rebuild IS the construction -- every line takes a
 * local store and ends M in this core's cache), flush every line of it (the
 * WbM puts the home directory back to I and drops the previous cell's
 * copies), then settle.
 *
 * ONE DIFFERENCE, AND IT IS THE POINT: only the ring's OWN lines are touched.
 * A contiguous extent is flushed by walking its address range; a list is not
 * contiguous, and flushing the range it spans would flush the PRESSURE's
 * arena too -- the two are interleaved in the same hugepages, differing only
 * in a set-index bit -- which would erase the pressure pool's working set
 * between cells and make every rung's first seconds a cold-start artifact. */
static void hi_list_reset(hi_victim_t *v)
{
    v->list_head = hi_chain_build_list(v->list, v->list_lines, v->list_block,
                                       v->seed);
    for (uint64_t i = 0; i < v->list_lines; i++)
        hi_flush_line((void *)(uintptr_t)v->list[i]);
    _mm_sfence();
    usleep(50 * 1000);
}

/* The co-run walk over a WRAPPING list ring (ds §3.2).
 *
 * THREE THINGS DIFFER FROM hi_walk_pass(), all of them consequences of the
 * ring having no end:
 *
 *   1. THE CURSOR IS COUNTED, NOT COMPUTED.  block = consumed / list_block,
 *      monotone across laps.  The holder's lead window and the G2 late check
 *      are both in that monotone space; only the address lookup wraps.
 *   2. THERE IS NO `exhausted`.  The chain never terminates, so the window
 *      always ends on the clock.  A cell that would have run out of extent on
 *      a single-pass row simply laps here -- which is intended: the holder
 *      re-writes each line once per lap, so a re-visit is still a forward
 *      (G1 is what proves that per cell, and a lap that outran the holder
 *      shows up as a late block, not as a silent self-hit).
 *   3. BLOCK 0 IS DROPPED, and only lap 0 has one.  The holder's sweep starts
 *      at block 1, so the ring's first block is never written before the
 *      probe reaches it; on later laps that same address range is block
 *      nblocks, 2*nblocks, ... and IS swept.  Because the counted cursor is
 *      monotone, "b == 0" selects exactly the first lap's first block. */
static void hi_list_walk_pass(hi_victim_t *v)
{
    const double tw0 = v->t_cmd + v->warmup_s;
    const double tw1 = tw0 + v->window_s;
    const uint64_t blk    = v->list_block;
    const uint64_t nblock = v->list_lines / v->list_block;

    uint64_t *p = v->list_head;
    uint64_t  consumed = 0, n = 0, ndrop = 0, cur = 0;

    v->exhausted         = 0;
    v->buf_full          = 0;
    v->late_blocks       = 0;
    v->press_late_blocks = 0;
    cur_publish(0);

    for (;;) {
        double t = now_s();
        if (t >= tw1) break;
        if (!p) { v->exhausted = 1; break; }   /* a broken chain, not an end */

        uint64_t b = consumed / blk;           /* the block this sample is in */

        host_op_result_t r;
        host_load_chase((void *const *)p, v->hops, &r);
        consumed += v->hops;
        p = (uint64_t *)(uintptr_t)r.value_observed;

        uint64_t nb = consumed / blk;
        if (nb != cur) {
            cur = nb;
            cur_publish(cur);
            if (v->holder && hi_interf_done_block_now(v->holder) < cur)
                v->late_blocks++;
        }

        if (t < tw0)                  { ndrop++; continue; }
        if (b == 0)                   { ndrop++; continue; }  /* never swept */
        if (n >= v->nmax)             { v->buf_full = 1; break; }
        v->ticks[n] = r.latency_ticks;
        v->blk[n]   = (uint32_t)(b % nblock);
        n++;
        v->nsamp = n;
    }

    v->nsamp        = n;
    v->ndrop        = ndrop;
    v->final_block  = cur;
    v->lines_walked = consumed;
}

static void *hi_victim_fn(void *argp)
{
    hi_victim_t *v = argp;
    /* 0 == pinning failed (plat_cpu.h:125-128).  An unpinned victim measures
     * whatever socket the scheduler feels like, with that core's prefetchers
     * still on -- the wrong number, silently.  Fatal; main turns it into a
     * REFUSED before any cell runs. */
    v->ramp_floor_ticks = plat_cpu_pin_and_ramp(v->cpu);
    v->pin_err          = (v->ramp_floor_ticks == 0);
    v->ready = 1;
    for (;;) {
        while (!v->go) {
            if (v->quit) return NULL;
            _mm_pause();
        }
        switch ((hi_vmode_t)v->mode) {
        case HI_V_RING:
            hi_ring_pass(v, v->dur_s);
            break;
        case HI_V_RESET:
            hi_extent_reset(v->ext, v->ext_bytes, v->seed, &v->head);
            cur_publish(0);
            break;
        case HI_V_WALK:
            hi_walk_pass(v);
            break;
        case HI_V_LIST_RESET:
            hi_list_reset(v);
            cur_publish(0);
            break;
        case HI_V_LIST_WALK:
            hi_list_walk_pass(v);
            break;
        default:
            break;
        }
        /* THE THREAD clears go, and does it BEFORE publishing done.  Main
         * never writes go except to start a command, so it cannot race the
         * thread's exit from the park spin.  (Having main clear go after
         * seeing done was the obvious shape and it deadlocks: if the thread
         * is preempted between done=1 and its next read of go, main's next
         * victim_start sets go=1 again and the thread waits on go==0
         * forever.)  x86 store order makes done==1 imply go==0 is already
         * visible, so main's later go=1 always lands on a parked thread. */
        v->go   = 0;
        v->done = 1;
    }
}

/* Issue one command without waiting, so main can time the co-run window from
 * the same clock reading the victim uses for its warmup boundary.  Must be
 * called only when the previous command has completed (done == 1) or before
 * the first one. */
static void victim_start(hi_victim_t *v, hi_vmode_t mode)
{
    v->nsamp = 0;
    v->ndrop = 0;
    v->done  = 0;
    v->mode  = (int)mode;
    v->t_cmd = now_s();
    __atomic_thread_fence(__ATOMIC_RELEASE);
    v->go    = 1;
}

/* Wait for the current command.  0 = finished, 1 = timeout (a stuck victim,
 * which is a hard cell failure). */
static int victim_wait(hi_victim_t *v)
{
    double t0 = now_s();
    while (!v->done) {
        if (now_s() - t0 > HI_VICTIM_TIMEOUT_S) {
            fprintf(stderr, "[victim] timeout in mode %d\n", v->mode);
            return 1;
        }
        sleepf(0.001);
    }
    return 0;
}

static int victim_run(hi_victim_t *v, hi_vmode_t mode)
{
    victim_start(v, mode);
    return victim_wait(v);
}

/* ------------------------------------------------------------------ */
/* Cell machinery                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    exp_ctx_t    *ctx;
    cfg_t        *cfg;
    bw_buf_t     *ring;
    bw_buf_t     *ext;
    bw_buf_t     *unrel;
    bw_buf_t     *press;
    hip_ctl_t    *pctl;
    hip_worker_t *pw;
    int           npw;
    _Atomic uint32_t *press_cov;   /* GDir `shared`: per-block covered lines */
    bw_imc_t             *imc;   /* home-socket iMC CAS; NULL = unavailable  */
    plat_cha_sampler_t   *cha;   /* --cha-group sampler; NULL = unavailable  */
    /* path1 v3.  Both NULL on every h_* row. */
    hi_pair_pool_t       *pair;  /* the forwarding pressure generator, §3.4  */
    bw_vcore_t           *vcore; /* the probe core's own forward counters    */
    /* ldir rows: MEM_LOAD_RETIRED L1/L2/L3 hit + L3 miss summed over the
     * pair CONSUMER cpus (BW_VCORE_SET_LEVELS).  The x axis is the
     * consumers' touches; a touch that hits the consumer's OWN L1/L2 is not
     * a forward, so (L1+L2 hits)/touches is the self-hit fraction that would
     * inflate x.  Loads only -- a `wr` consumer's RFOs are not retired loads
     * and the raw log says N/A. */
    bw_core_pend_t       *press_lvl;
    /* ---- ldir_sf_busy (ds 2026-08-21-ldir-sf-busy) --------------------- *
     * A DIFFERENT COUNTER INSTRUMENT FROM EVERY OTHER ROW, and it has to be.
     * The rows above read plat_cha_sampler, which returns per-SOCKET SUMS
     * over ~34 CHAs.  This experiment's whole subject is ONE CHA, and a
     * 34-slice sum buries it: the pressure is aimed at CHA X, so X's own
     * counters move by orders of magnitude while the sum moves by a few
     * percent.  plat_cha_t keeps the per-CHA cells (plat_cha_at), so X, the
     * requester-side X' and the control Y come out of ONE snapshot.
     *
     * The two instruments cannot both run: each programs every CHA box.  So
     * an sfb row starts no sampler, and its s0_e* / s1_e* columns are the
     * socket SUMS of the same four events (plat_cha_sum) -- the same shape as
     * every other row's, from a different reader. */
    plat_cha_t          *chah;
    int                  cha_prog;      /* the group programmed, or -1       */
    /* The FILTER0 tid the last sfb_program() wrote, and the cpu it came from.
     * Carried so raw/pmon_passes.csv can stamp every row with whether it is a
     * class average or one core's number -- a reader must never have to work
     * that out from the pass number. */
    int                  cha_tid;       /* PLAT_CHA_TID_OFF when unfiltered  */
    int                  cha_tid_cpu;   /* -1 when unfiltered                */
    int                  pass_csv_hdr;  /* raw/pmon_passes.csv header written */
    sfb_summary_t       *summ;         /* report.txt's per-pass table, or NULL */
    bw_buf_t            *sfb_pool;      /* the hugepages the lists come from */
    volatile uint64_t  **sfb_ring;      /* the probe's ring (always CHA X)   */
    long                 ring_n;
    volatile uint64_t  **arena[HI_SFB_NREL];   /* the pressure's, per cha_rel */
    long                 arena_n[HI_SFB_NREL];
    /* ---- the MIXTURE line's HOST half (mixture-line ds §3.1) -------------
     * A device pressure puts its port-0 family's VAs in @arena above (G7
     * samples them, the poke thread pokes them), so the mixture's SECOND
     * generator -- the 16-core cold-read pool -- needs a list of its own.
     * It is enumerated exactly as a pure `alloc.host` line's is, from the
     * same filter, so the two halves land in the same set-half of the same
     * CHA and the cold-read pool is the pure line's generator unchanged.
     * NULL / 0 on every line but `mix`. */
    volatile uint64_t  **harena[HI_SFB_NREL];
    long                 harena_n[HI_SFB_NREL];
    /* G-M3's two histograms, kept for the manifest and report.txt: how many
     * of the device family's sets the host arena does NOT reach (0 = the two
     * arenas really share their sets) and how many sets each side touches. */
    int                  mix_uncovered;
    int                  mix_dev_sets, mix_host_sets;
    /* How many candidate lines the host arena dropped for being the device
     * family's.  A diagnostic, not a gate: it is EXPECTED to be non-zero
     * (both lists come out of one window) and its job is to make the
     * exclusion visible in the manifest rather than implicit. */
    long                 mix_overlap_skipped;
    double               purity_min;    /* the worst list's sampled purity   */
    /* G14's first half, kept for the manifest: the smallest and largest number
     * of arena lines landing in ONE set of the band (ds §7).  -1 / 0 when the
     * run has no device arena. */
    long                 arena_hist_min, arena_hist_max;
    /* G23's two numbers (mixture_pressure ds §5.3), kept for the manifest for
     * the same reason: the `nonres` control is EXPECTED to collapse, so the
     * bucket count has to reach the CSV as a fact rather than only as a
     * refusal.  -1 / 0 when the run has no device arena or no band. */
    int                  arena_bucket_n, arena_bucket_ok;
    long                 arena_bucket_max;
    /* Per-cha_rel carry-over between the four PMON passes of one (rep, rung):
     * pass 1 is the only pass that counts INSERTS, and passes 2-4's reject and
     * activity figures are per-insert ratios.  Pass 1 always runs first
     * (hi_sfb_plan's order), so the denominator is available -- and when it
     * was not run at all the ratio columns stay EMPTY rather than being
     * divided by a guess. */
    double               pass1_ins[HI_SFB_NREL];
    double               base_ins[HI_SFB_NREL];  /* the same at rung 0       */
    /* G-F1a's baseline (ablation ds §4).  A `flush` pool is judged by its
     * evictions NOT moving, so the verdict needs this run's own ambient --
     * the rung-0 SF_EVICTION rate at CHA X, per relation.  It is filled on
     * pass 4 at rung 0 and stays -1 until then, which is why G-F1a returns 0
     * without it: a gate with no baseline has no verdict. */
    double               base_sf_evict[HI_SFB_NREL];
    /* Pass 5's pair of the same two, on the PRESSURE's queue.  Kept apart
     * from pass 1's because they count DIFFERENT queues: adding them is right
     * for a queue-agnostic numerator (pass 4) and wrong for a per-queue one
     * (passes 2 and 3), and a single field could not express that. */
    double               pass5_ins[HI_SFB_NREL];
    double               base5_ins[HI_SFB_NREL];
    int                  plan_has_pass5;         /* the plan contains pass 5 */
    /* G14's INSERT HALF, carried the same way and for the same reason.  The
     * ratio "PRQ inserts per DEVICE op" needs a numerator only the witness
     * pass counts and a denominator port 0 reports in every cell; pass 4,
     * which carries the eviction rate, is a LATER cell of the same (rep,
     * rung).  Storing the RATIO rather than the two rates is what keeps the
     * verdict exact across that gap -- both terms came out of one window.
     * -1 = the witness pass has not run at this rung. */
    double               dev_ins_per_op[HI_SFB_NREL];
    /* The (rep, rung) pass1_ins belongs to.  The plan makes all the cells of
     * one (rep, rung) contiguous, so a change here is where the denominator
     * must be FORGOTTEN -- otherwise a pass-2 cell whose own pass 1 did not
     * run would quietly divide by the PREVIOUS rung's insert count, and every
     * reject ratio in that row would be wrong by the ratio of two loads. */
    int                  last_rep;
    double               last_rung;
    /* ---- the device rows: the actor, and this cell's G12 first half ------- */
    hi_dev_t            *dev;          /* NULL on every host row                 */
    int                  walk_shadow_ok;
    /* alloc.dev: one port-0 family per cha_rel (CHA X or Y, set-half 1), solved
     * once per run and copied into dev->w0 per cell; k0 is the arena's log2 */
    plat_walk_t          dev_arena[HI_SFB_NREL];
    int                  dev_arena_ok[HI_SFB_NREL];
    int                  dev_k0;
    /* ---- the mixture-RESIDENT line's second family (ds §3.3) --------------
     * The `nonres` arm's, over the SAME band and the same sets: the arm swaps
     * it into dev->w0 per cell.  Its VA list exists for one reason -- the host
     * pool must exclude it as well, so all three arms read the same host
     * lines. */
    plat_walk_t          dev_arena_nr[HI_SFB_NREL];
    volatile uint64_t  **arena_nr[HI_SFB_NREL];
    long                 arena_nr_n[HI_SFB_NREL];
    int                  dev_k0_nr;
    int                  nr_bucket_n;
    long                 nr_bucket_max, nr_set_max;
    /* the host pool's measured per-set density, and the `host_only` arm's
     * reference readings this (rep, rung)'s other arms are judged against
     * (G-R3) and differenced from (c_dev).  -1 = not collected yet. */
    long                 mix_host_hist_min, mix_host_hist_max;
    double               mix_host_bps_ref[HI_SFB_NREL];
    double               mix_occ_ref[HI_SFB_NREL];
    /* ---- v2.1's PIN POOL (ds §14.3) --------------------------------------
     * One list per cha_rel, P x K lines, ROUND-ROBIN OVER THE SETS (see
     * sfb_build_pin()): pair i's two buffers are contiguous slices of it, and
     * ordering it set-major would put all P lines of one set on ONE core --
     * P = 22 in a 16-way L2 set, so they would thrash out of the private
     * cache and stop being snoop-filter entries at all, which is the exact
     * failure the pool exists to avoid. */
    volatile uint64_t  **pin[HI_SFB_NREL];
    long                 pin_n[HI_SFB_NREL];
    long                 pin_hist_min, pin_hist_max;
    long                 pin_overlap;      /* family lines IN the list; must be 0 */
    long                 pin_skipped_family; /* family lines the build rejected */
    long                 pin_sets;         /* distinct sets the pin list hits */
    double               pin_purity;
    uint64_t             pin_buf_lines;    /* per pair buffer                 */
    uint64_t             pin_chunk_lines;  /* the consumer's pacing unit      */
    /* ---- the CLST witness (--clst) --------------------------------------- */
    clst_mon_t          *clst;             /* NULL unless --clst              */
    struct avmm_mem      clst_mem;         /* our own BAR2 view, for the re-arm */
    int                  clst_mem_ok;
    /* Cells whose per-cell CLST re-arm did NOT go through (2026-08-26).  Every
     * one of them reports zeros that mean "no capture", not "no snoops". */
    int                  clst_rearm_fail;
    uint64_t             clst_lo, clst_hi; /* the filtered PA span            */
    long                 clst_selftest;    /* G18: -1 not run, else the count */
    char          run_id[128];
} env_t;

/* Bytes the PRESSURE generator has delivered so far, in lines, whichever
 * generator this row uses.  One accessor so the window total, the 100 ms
 * short bins and their COV all come from the same series -- an l2f row read
 * through hip_lines_sum() alone would report a flat zero and its bin_cov
 * witness would be silently meaningless. */
static uint64_t press_lines_now(env_t *e)
{
    /* THE MIXTURE HAS TWO GENERATORS AND THIS COUNTER IS THE HOST ONE'S.
     * Everything that reads it -- press_bw, the in-window bins, G3 -- is
     * about the pool that hip_release() paced; the device half is counted by
     * its own AR-fire counter (p0_ops) and reported in its own column, and
     * summing them here would give both a rate neither of them ran at. */
    if (e->dev && e->cfg->dev_press && !e->cfg->mix_press)
        return atomic_load_explicit(&e->dev->p0_ops, memory_order_acquire);
    if (e->pair) {
        hi_pair_counts_t q;
        hi_pair_snap(e->pair, &q);
        return q.consumer_lines;
    }
    return hip_lines_sum(e->pw, e->npw);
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
    double m = mean_of(v, n), s = 0.0;
    for (int i = 0; i < n; i++) s += (v[i] - m) * (v[i] - m);
    return sqrt(s / (double)(n - 1));
}

static int group_is_ahead(hi_group_t g)
{
    return g == HI_G_AHEAD_RD || g == HI_G_AHEAD_WR;
}

static const char *target_str(char *buf, size_t n, double t)
{
    if (t <= -2.0)    snprintf(buf, n, "slaved");
    else if (t < 0.0) snprintf(buf, n, "unpaced");
    else              snprintf(buf, n, "%.2f", t);
    return buf;
}

/* ds §8.8: `ahead`'s tail mixes block-boundary effects with sweeper jitter,
 * so the raw log carries the co-run distribution BY BLOCK POSITION -- ten
 * equal slices of [0, final_block] with their sample count and mean per-hop
 * ns.  That is the quicklook check the caption rule depends on. */
static void log_block_profile(FILE *lf, const hi_victim_t *v, uint64_t final_block)
{
    if (!lf || !v->nsamp) return;
    uint64_t cnt[HI_BLOCK_DECILES];
    double   sum[HI_BLOCK_DECILES];
    memset(cnt, 0, sizeof(cnt));
    memset(sum, 0, sizeof(sum));
    uint64_t span = final_block ? final_block : 1;
    for (uint64_t i = 0; i < v->nsamp; i++) {
        uint64_t d = (uint64_t)v->blk[i] * HI_BLOCK_DECILES / span;
        if (d >= HI_BLOCK_DECILES) d = HI_BLOCK_DECILES - 1;
        cnt[d]++;
        sum[d] += host_tsc_to_ns(v->ticks[i]) / (double)v->hops;
    }
    fprintf(lf, "co_run by block decile (n / mean ns):");
    for (int d = 0; d < HI_BLOCK_DECILES; d++)
        fprintf(lf, " %llu/%.1f", (unsigned long long)cnt[d],
                cnt[d] ? sum[d] / (double)cnt[d] : 0.0);
    fprintf(lf, "\n");
}

/* One cell: the full sequence, one CSV row, one raw log.
 *
 * Returns 0 on success, 1 on a recoverable cell failure, and 2 on a VICTIM
 * TIMEOUT, which the sweep must treat as fatal.  The distinction matters:
 * victim_wait() gives up while the thread is still inside its command, so the
 * go/done handshake is desynchronized -- the next victim_start() would set go
 * on a thread that never parked, that thread would finish the OLD command and
 * publish done, and the next cell would record samples from the wrong phase.
 * That is bad data wearing a valid row, which is worse than a crash, so the
 * caller stops the sweep instead of counting a failure. */
static int run_cell(env_t *e, const hi_cell_t *c, uint32_t *gate_out,
                    double *co_p50_out, double *cover_out)
{
    cfg_t            *cfg  = e->cfg;
    hi_victim_t      *v    = &g_victim;
    hi_interf_pool_t  pool;
    /* The HOLDER pool (ds §3.1): the same ahead_wr machine as the interferer,
     * with the sweeper cap lifted, on its own cpu list.  Per cell and not per
     * run for the two reasons the interferer is: hi_ahead_fn sweeps the extent
     * exactly ONCE per go edge, and a parked pool's workers busy-spin, which
     * would burn package power through the solo and recovery passes the delta
     * is measured against. */
    hi_interf_pool_t  hold;
    int               have_pool = 0, have_hold = 0;
    uint32_t          gate = 0;
    int               rc = 0;
    char              started[64], ended[64], vt_s[32], it_s[32];
    hi_dist_t         db, dc, da;

    memset(&pool, 0, sizeof(pool));
    memset(&hold, 0, sizeof(hold));
    memset(&db, 0, sizeof(db));
    memset(&dc, 0, sizeof(dc));
    memset(&da, 0, sizeof(da));
    utc_now(started, sizeof(started));

    char name[128];
    snprintf(name, sizeof(name), "cell.%04d.%s.rep%d.log",
             c->cell_seq, HI_GROUP_NAMES[c->group], c->rep);
    /* Same identity the raw log carries, so a sample record and its cell log
     * can be matched without a lookup table. */
    snprintf(g_hi_cell_label, sizeof(g_hi_cell_label),
             "cell=%d rep=%d group=%s vt=%.2f it=%.2f",
             c->cell_seq, c->rep, HI_GROUP_NAMES[c->group],
             c->victim_target, c->interf_target);
    FILE *lf = plat_report_raw(e->ctx->rep, name);
    if (lf) {
        fprintf(lf, "cell=%d rep=%d group=%s victim_target=%s interf_target=%s "
                "started=%s\n", c->cell_seq, c->rep, HI_GROUP_NAMES[c->group],
                target_str(vt_s, sizeof(vt_s), c->victim_target),
                target_str(it_s, sizeof(it_s), c->interf_target), started);
        fflush(lf);
    }

    /* ---- 1. extent reset (ds §3) ---------------------------------------- */
    v->seed = cfg->seed * 1000003ull + (uint64_t)c->cell_seq;
    double t_reset = now_s();
    if (victim_run(v, HI_V_RESET) != 0) {
        if (lf) fprintf(lf, "FAILED: extent reset timed out\n");
        rc = 2;
        goto done;
    }
    t_reset = now_s() - t_reset;

    /* ---- 2. solo_before: the ring, with no pool alive -------------------- */
    v->drop_block0 = 0;
    v->dur_s       = cfg->solo_s;
    /* ds §6 witness (DRAM rows only -- e->imc is NULL for h_hdm, see the
     * file header comment): bracket the solo pass with the home-socket iMC
     * CAS counters, donor-style (host_bw_lat_probe.c's run_victim_solo). */
    bw_imc_res_t solo_imc0, solo_imc1;
    int solo_imc_ok = e->imc && (bw_imc_read(e->imc, &solo_imc0) == 0);
    if (victim_run(v, HI_V_RING) != 0) {
        if (lf) fprintf(lf, "FAILED: solo_before timed out\n");
        rc = 2;
        goto done;
    }
    if (solo_imc_ok) solo_imc_ok = (bw_imc_read(e->imc, &solo_imc1) == 0);
    hi_dist(v->ticks, v->nsamp, v->hops, &db, "solo_before");

    double solo_cas_per_hop = -1.0;
    if (solo_imc_ok && db.n > 0) {
        uint64_t rd = solo_imc1.cas_read - solo_imc0.cas_read;
        solo_cas_per_hop = (double)rd / ((double)db.n * (double)cfg->hops);
    }
    if (lf) {
        if (solo_cas_per_hop >= 0.0)
            fprintf(lf, "witness solo_cas_per_hop=%.3f (ds §6 expects ~1) %s\n",
                    solo_cas_per_hop,
                    solo_cas_per_hop < HI_SHALLOW_CAS_HOP
                        ? "-- WARN: far from 1, chase may not be reaching DRAM"
                        : "-- ok");
        else
            fprintf(lf, "witness solo_cas_per_hop=N/A (%s)\n",
                    hi_row_is_dram(cfg->row)
                        ? "iMC counter unavailable"
                        : "ds §6: the iMC witness does not apply to h_hdm");
    }

    /* ---- 3a. the holder pool (path1 v3, ds §3.1) ------------------------ *
     * Started BEFORE the interferer so its Wa-block head start is already
     * being filled while the interferer settles: an inwin_* interferer aims
     * at the block the probe is inside, and a line it touches before the
     * holder has written it would be conflicting with nothing. */
    if (cfg->l2f) {
        hi_interf_cfg_t hc;
        memset(&hc, 0, sizeof(hc));
        hc.group         = HI_G_AHEAD_WR;   /* write: the line must end M    */
        hc.nthreads      = cfg->nhcpu;
        hc.cpus          = cfg->hcpu;
        hc.extent_base   = (char *)e->ext->base;
        hc.extent_blocks = cfg->extent_blocks;
        hc.wa_blocks     = (uint64_t)cfg->wa_blocks;
        hc.cur_block     = &g_cur_block;
        hc.pin_freq      = 1;
        hc.sweep_all     = 1;               /* every holder is another L2    */
        hc.redirty       = cfg->holder_redirty;   /* ldir: ds §3.2          */
        if (hi_interf_start(&hold, &hc) != 0) {
            fprintf(stderr, "[cell] holder pool failed to start\n");
            if (lf) fprintf(lf, "FAILED: holder hi_interf_start\n");
            rc = 1;
            goto done;
        }
        have_hold = 1;
        hi_interf_release(&hold, -2.0);     /* slaved: the rate is ignored   */
    }

    /* ---- 3b. the interferer --------------------------------------------- */
    if (c->group != HI_G_NONE) {
        hi_interf_cfg_t ic;
        memset(&ic, 0, sizeof(ic));
        ic.group         = c->group;
        ic.nthreads      = cfg->interf_threads;
        ic.cpus          = cfg->icpu;
        ic.unrel_base    = (char *)e->unrel->base;
        ic.unrel_lines   = e->unrel->bytes / HI_LINE;
        ic.extent_base   = (char *)e->ext->base;
        ic.extent_blocks = cfg->extent_blocks;
        ic.wb_blocks     = (uint64_t)cfg->wb_blocks;
        ic.wa_blocks     = (uint64_t)cfg->wa_blocks;
        ic.w_in_blocks   = (uint64_t)cfg->w_in_blocks;
        ic.cur_block     = &g_cur_block;
        ic.pin_freq      = 1;
        /* ds §3.3: 16 lines, not the 256-line default.  The chunk is the
         * BURST SIZE at a fixed rate, and a 256-line burst arrives rarely
         * enough that a victim's p50 never meets it (path1 log.md §9.3). */
        ic.chunk_lines   = (uint64_t)cfg->interf_chunk_lines;
        if (hi_interf_start(&pool, &ic) != 0) {
            fprintf(stderr, "[cell] interferer pool failed to start\n");
            if (lf) fprintf(lf, "FAILED: hi_interf_start\n");
            rc = 1;
            goto done;
        }
        have_pool = 1;
        hi_interf_release(&pool, c->interf_target);
    }
    /* Let the ahead sweeper fill blocks 1..Wa before the victim starts; for
     * the paced groups this is the pacing settle time.  It runs whenever
     * EITHER pool is alive -- on a path1 v3 `none` cell the holder pool is
     * the one that needs it, and skipping it there would start the probe on
     * an unswept block 1 and set G2 on the row that defines the baseline. */
    if (have_pool || have_hold) sleepf(0.100);

    /* ---- 3c. GDir `shared`: clear the per-cell coverage state ------------ *
     * The workers are parked here, so their bitmaps and cursors are stable.
     * cov[] is per-CELL, not per-run: press_cover asks what the pressure did
     * ahead of THIS walk. */
    if (cfg->gdir && cfg->press_shared && e->npw > 0) {
        if (e->press_cov)
            memset(e->press_cov, 0,
                   (size_t)cfg->extent_blocks * sizeof(*e->press_cov));
        for (int i = 0; i < e->npw; i++) {
            e->pw[i].dup_lines  = 0;
            /* Wa-1, NOT 0.  The sweeper's first target is block 0+Wa, so
             * blocks 1..Wa-1 are never swept at all -- the probe is already
             * past them before a fixed Wa-block lead can exist.  Starting
             * done_block at 0 made the probe's very first block crossing
             * count as late on EVERY cell, which lit gate G2 on every non-zero
             * rung of the 2026-08-21 smoke and would have hidden a real
             * stall behind a constant 1. */
            e->pw[i].done_block = (uint64_t)cfg->wa_blocks > 0
                                ? (uint64_t)cfg->wa_blocks - 1 : 0;
            e->pw[i].cur_target = -1;
            e->pw[i].k          = 0;
            if (e->pw[i].bm) hi_press_bm_clear(e->pw[i].bm);
        }
    }

    /* ---- 4. the pressure ------------------------------------------------- *
     * Two different generators, one rung ladder.  The h_* rows stream cold
     * memory (hip_worker_fn); the path1 v3 rows forward between cores
     * (hi_pair, ds §3.4).  Both are commanded in aggregate GiB/s and both
     * report what they achieved into victim_achieved_gib_s, so the x axis of
     * a figure means "the bandwidth the rest of the socket was doing" on
     * either -- but NOT the same kind of bandwidth, which is blind spot 2 of
     * the path1 v3 caption. */
    if (c->victim_target != 0.0) {
        if (e->pair) hi_pair_release2(e->pair, c->victim_target,
                                      c->press_op == HI_PRESS_OP_WR);
        else         hip_release(e->pctl, e->npw, c->victim_target,
                                 (cfg->gdir && cfg->press_shared)
                                     ? HI_PRESS_SHARED_CHUNK_LINES * HI_LINE
                                     : cfg->chunk_b);
    }

    /* ---- 5. the co-run walk --------------------------------------------- */
    /* Block 0 is never swept -- hi_sweep_once starts at block 1 -- so its
     * samples are not the corner this cell claims to measure and are dropped.
     * True for an ahead_* interferer and for the path1 v3 holder pool alike. */
    v->drop_block0 = group_is_ahead(c->group) || have_hold;
    v->holder      = have_hold ? &hold : NULL;
    /* Only when the pool was actually RELEASED: a parked pool retires no
     * block, so a rung-0 cell would count every block as late. */
    if (cfg->gdir && cfg->press_shared && c->victim_target != 0.0) {
        v->press_ws = e->pw;
        v->press_n  = e->npw;
    } else {
        v->press_ws = NULL;
        v->press_n  = 0;
    }
    v->warmup_s    = cfg->warmup_s;
    v->window_s    = cfg->window_s;
    victim_start(v, HI_V_WALK);

    double tw0 = v->t_cmd + cfg->warmup_s;
    while (now_s() < tw0 && !v->done) sleepf(0.002);

    hi_interf_counts_t k0, k1, kf;
    memset(&k0, 0, sizeof(k0));
    memset(&k1, 0, sizeof(k1));
    memset(&kf, 0, sizeof(kf));
    /* CHA sampler + iMC bracket (ds §6): the SAME [t0,t1] window as the
     * interferer snapshot and press/interf bandwidth below -- read_now()
     * publishes cumulative totals as of NOW, so a read here and one at t1
     * nets to exactly this window's own traffic (the file header's WORK-IDLE
     * note).  Failure leaves the *_ok flag 0 and the CSV columns empty. */
    uint64_t cha0[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS];
    uint64_t cha1[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_EVENTS];
    bw_imc_res_t co_imc0, co_imc1;
    int cha_ok0 = 0, cha_ok1 = 0, co_imc_ok0 = 0, co_imc_ok1 = 0;
    memset(cha0, 0, sizeof(cha0));
    memset(cha1, 0, sizeof(cha1));

    hi_pair_counts_t q0, q1;
    bw_vcore_res_t   vc0, vc1;
    int vc_ok0 = 0, vc_ok1 = 0;
    memset(&q0, 0, sizeof(q0));
    memset(&q1, 0, sizeof(q1));
    memset(&vc0, 0, sizeof(vc0));
    memset(&vc1, 0, sizeof(vc1));

    hi_interf_counts_t kh0, kh1;          /* ldir: holder lines in-window   */
    bw_core_pend_res_t lv0, lv1;
    int lv_ok0 = 0, lv_ok1 = 0;
    memset(&kh0, 0, sizeof(kh0));
    memset(&kh1, 0, sizeof(kh1));
    memset(&lv0, 0, sizeof(lv0));
    memset(&lv1, 0, sizeof(lv1));
    if (have_pool) hi_interf_snap(&pool, &k0);
    if (have_hold) hi_interf_snap(&hold, &kh0);
    if (e->pair)   hi_pair_snap(e->pair, &q0);
    if (e->press_lvl) lv_ok0 = (bw_core_pend_read(e->press_lvl, &lv0) == 0);
    if (e->cha) { plat_cha_sampler_read_now(e->cha, cha0); cha_ok0 = 1; }
    if (e->imc) co_imc_ok0 = (bw_imc_read(e->imc, &co_imc0) == 0);
    /* ds §5 G1.  Per-CORE counters on the probe cpu alone, so unlike every
     * socket-wide figure in this file they belong to the probe and to nothing
     * else -- the holder cores, the interferer and the pair pool all run on
     * other cpus and cannot land in them. */
    if (e->vcore) vc_ok0 = (bw_vcore_read(e->vcore, &vc0) == 0);
    uint64_t lines0 = press_lines_now(e);
    double   t0 = now_s(), tprev = t0;
    uint64_t lprev = lines0;

    /* 100 ms short bins (donor), but polled at 5 ms so the window CLOSES with
     * the victim instead of up to a whole bin late -- t1 bounds both the
     * interferer snapshot and the pressure byte count, and a 100 ms tail past
     * the victim's last sample would smear 5 % of the window into the rate. */
    double bins[HI_MAX_BINS];
    int    nbins = 0;
    while (!v->done) {
        double tb = now_s();
        while (!v->done && now_s() - tb < HI_BIN_S) sleepf(0.005);
        double   tn = now_s();
        uint64_t ln = press_lines_now(e);
        /* Skip a stub final bin: its width is too short for a meaningful
         * rate, and it would inflate the COV that the raw log reports.  Its
         * bytes still count in the window total below. */
        if (nbins < HI_MAX_BINS && tn - tprev > 0.5 * HI_BIN_S)
            bins[nbins++] = (double)(ln - lprev) * (double)HI_LINE
                            / (tn - tprev) / (double)(1ULL << 30);
        lprev = ln;
        tprev = tn;
        if (tn - t0 > cfg->window_s + HI_WALK_SLACK_S) break;
    }
    double   t1     = now_s();
    uint64_t lines1 = press_lines_now(e);
    /* Snap the interferer HERE, before anything is parked.  The counters were
     * cleared at release, so they also carry the warmup and the 100 ms
     * pre-fill; only k1-k0 over [t0,t1] is the window's own work, and only
     * that may be divided by window_s. */
    if (have_pool) hi_interf_snap(&pool, &k1);
    if (have_hold) hi_interf_snap(&hold, &kh1);
    if (e->pair)   hi_pair_snap(e->pair, &q1);
    if (e->press_lvl) lv_ok1 = (bw_core_pend_read(e->press_lvl, &lv1) == 0);
    if (e->cha) { plat_cha_sampler_read_now(e->cha, cha1); cha_ok1 = 1; }
    if (e->imc) co_imc_ok1 = (bw_imc_read(e->imc, &co_imc1) == 0);
    if (e->vcore) vc_ok1 = (bw_vcore_read(e->vcore, &vc1) == 0);

    if (victim_wait(v) != 0) {
        if (lf) fprintf(lf, "FAILED: co-run walk timed out\n");
        rc = 2;
        goto done;
    }
    uint64_t samples     = v->nsamp;
    uint64_t dropped     = v->ndrop;
    uint64_t final_block = v->final_block;
    uint64_t late_blocks = v->late_blocks;
    int      exhausted   = v->exhausted;
    int      buf_full    = v->buf_full;
    v->holder = NULL;               /* `hold` dies at the end of this frame */

    /* ---- 6. park everything, then read the stable counters --------------- *
     * Nothing expensive may sit between the window's end and the park: the
     * ahead sweeper keeps working against a frozen cur_block until go drops,
     * and every millisecond of that lands in kf.  So the quantile sort (tens
     * of thousands of samples) and the block profile happen AFTER the park,
     * not here. */
    if (hip_park(e->pctl, e->pw, e->npw) != 0 && lf)
        fprintf(lf, "WARN: pressure park timeout\n");
    if (e->pair && hi_pair_park(e->pair) != 0) {
        gate |= HI_GATE_PARK_TIMEOUT;
        if (lf) fprintf(lf, "WARN: pair pool park timeout\n");
    }
    hi_interf_counts_t kh;
    memset(&kh, 0, sizeof(kh));
    if (have_hold) {
        if (hi_interf_park(&hold) != 0) gate |= HI_GATE_PARK_TIMEOUT;
        hi_interf_snap(&hold, &kh);     /* snap BEFORE stop frees the pool */
        hi_interf_stop(&hold);
        have_hold = 0;
    }
    if (have_pool) {
        /* A park timeout means a worker is still mid-window: its counters are
         * moving and the window did not end where the timestamps say. */
        if (hi_interf_park(&pool) != 0) gate |= HI_GATE_PARK_TIMEOUT;
        hi_interf_snap(&pool, &kf);
        hi_interf_stop(&pool);
        have_pool = 0;
    }
    /* Now summarise the co-run samples -- and it MUST happen here, before the
     * recovery pass, because the ring pass reuses the same v->ticks/v->blk
     * arrays. */
    hi_dist(v->ticks, v->nsamp, v->hops, &dc, "co_run");
    /* press_cover (ds 2026-08-21 §2.3): of the lines the probe read in this
     * window, what fraction had the pressure pool already touched?  Weighted
     * by where the probe actually spent its samples -- cov[b] is final long
     * before the probe reaches b, because the sweeper works a FIXED Wa blocks
     * ahead and retires b the moment the probe's cursor moves.
     *
     * MUST run here: the recovery pass reuses v->ticks and v->blk. */
    double press_cover = 0.0;
    uint64_t press_dup = 0;
    if (cfg->gdir && cfg->press_shared && e->press_cov && v->nsamp) {
        double acc = 0.0;
        for (uint64_t i = 0; i < v->nsamp; i++) {
            uint32_t b = v->blk[i];
            if ((uint64_t)b < cfg->extent_blocks)
                acc += (double)atomic_load_explicit(&e->press_cov[b],
                                                    memory_order_relaxed);
        }
        press_cover = acc / (double)v->nsamp / (double)HI_LINES_PER_BLOCK;
    }
    if (cfg->gdir && cfg->press_shared) press_dup = hip_dup_sum(e->pw, e->npw);
    uint64_t press_late = v->press_late_blocks;
    log_block_profile(lf, v, final_block);

    /* ---- 7. recovery_after: the ring again, with no pool alive ----------- */
    v->drop_block0 = 0;
    v->dur_s       = cfg->recovery_s;
    if (victim_run(v, HI_V_RING) != 0) {
        if (lf) fprintf(lf, "FAILED: recovery timed out\n");
        rc = 2;
        goto done;
    }
    hi_dist(v->ticks, v->nsamp, v->hops, &da, "recovery");

    /* ---- 8. derived quantities ------------------------------------------ */
    {
    double window_s = t1 - t0;
    /* THE X AXIS.  On an h_* row it is the streaming pool's bytes; on a path1
     * v3 row it is the pair consumers' bytes, i.e. FORWARDED bytes.  One
     * column, two generators -- see the §4 comment above and blind spot 2. */
    double press_bw = window_s > 0.0
                    ? (double)(lines1 - lines0) * (double)HI_LINE / window_s
                      / (double)(1ULL << 30) : 0.0;
    /* path1 v3 derived quantities.  All of them stay at the "not measured"
     * sentinel on an h_* row so the CSV can write an EMPTY cell rather than a
     * measured zero. */
    double   pair_bw    = -1.0, pair_stall = -1.0, fwd_hop = -1.0;
    uint64_t pair_torn  = 0;
    uint64_t vce[4]     = { 0, 0, 0, 0 };
    int      vc_net_ok  = vc_ok0 && vc_ok1;
    if (e->pair && window_s > 0.0) {
        uint64_t pl = q1.consumer_lines - q0.consumer_lines;
        pair_bw   = (double)pl * (double)HI_LINE / window_s
                  / (double)(1ULL << 30);
        pair_torn = q1.torn_lines - q0.torn_lines;
        /* The stall FRACTION: consumer-nanoseconds spent waiting for a buffer,
         * over consumer-nanoseconds available.  npairs consumers each had
         * window_s of wall clock. */
        double avail_ns = window_s * 1e9 * (double)e->pair->npairs;
        pair_stall = avail_ns > 0.0
                   ? (double)(q1.consumer_stall_ns - q0.consumer_stall_ns)
                     / avail_ns : 0.0;
    }
    if (vc_net_ok) {
        vce[0] = vc1.offc_occ - vc0.offc_occ;
        vce[1] = vc1.offc_ins - vc0.offc_ins;
        vce[2] = vc1.clk      - vc0.clk;
        vce[3] = vc1.l1d_pend - vc0.l1d_pend;
        double loads = (double)samples * (double)cfg->hops;
        /* --vcore-set offcore repurposes these four counters (egress ds
         * §13.3), so NONE of them is an XSNP/REMOTE class: fwd_* must stay
         * EMPTY rather than be computed from the wrong events.  vce[] is
         * still filled -- the raw deltas ARE the reading P8 wants. */
        if (loads > 0.0 && cfg->vcore_set != BW_VCORE_SET_OFFCORE) {
            /* WHICH SLOTS ADD UP IS PER SET, and getting it wrong is silent.
             * XSNP (intra-socket): slot 0 alone is XSNP_FWD, the HitM
             * forward; slots 1 and 2 are the non-forward on-package cases.
             * REMOTE (cross-socket): slot 0 is REMOTE_HITM and slot 1 is
             * REMOTE_FWD, and BOTH are forwards from a far cache -- slot 2 is
             * REMOTE_DRAM, the negative control that must stay small. */
            fwd_hop = (cfg->vcore_set == BW_VCORE_SET_REMOTE)
                    ? (double)(vce[0] + vce[1]) / loads
                    : (double)vce[0] / loads;
        }
    }
    double bin_mean = 0.0;
    if (nbins > 0) {
        plat_dist_t bd;                    /* L0 owns the mean (plat_stats.h) */
        plat_dist_dbl(bins, (size_t)nbins, &bd);
        bin_mean = bd.mean;
    }
    double bin_cov  = (nbins > 1 && bin_mean > 0.5)
                    ? stdev_of(bins, nbins) / bin_mean : 0.0;

    uint64_t d_iters   = k1.iters         - k0.iters;
    uint64_t d_skipped = k1.skipped       - k0.skipped;
    uint64_t d_covered = k1.covered_lines - k0.covered_lines;
    /* Paced groups meter OPS in iters; ahead_* meters LINES TOUCHED there and
     * lines that landed in time in covered_lines (hi_interf.h).  An ahead
     * rate taken from iters would count late touches as delivered. */
    double interf_bw = window_s > 0.0
        ? (double)(group_is_ahead(c->group) ? d_covered : d_iters)
          * (double)HI_LINE / window_s / (double)(1ULL << 30) : 0.0;

    double delta   = dc.p50 - db.p50;
    double used_fr = cfg->extent_blocks
                   ? (double)final_block / (double)cfg->extent_blocks : 0.0;

    /* ---- 9. gates (hi_plan.h) ------------------------------------------- */
    if (c->group != HI_G_NONE && c->interf_target > 0.0) {
        if (interf_bw > HI_OVR_TARGET_FRAC * c->interf_target)
            gate |= HI_GATE_OVERSHOOT;
        else if (interf_bw < HI_SAT_TARGET_FRAC * c->interf_target)
            gate |= HI_GATE_SATURATED;
    }
    if (exhausted)                            gate |= HI_GATE_EXHAUSTED;
    if (samples < (uint64_t)cfg->min_samples) gate |= HI_GATE_FEW_SAMPLES;
    if (group_is_ahead(c->group)) {
        if (kf.overruns > 0)             gate |= HI_GATE_OVERRUN;
        if (kf.done_block < final_block) gate |= HI_GATE_COVERAGE;
    }
    if (db.p50 > 0.0
        && fabs(da.p50 - db.p50) > fmax(HI_RECOVERY_ABS_NS,
                                        HI_RECOVERY_REL * db.p50))
        gate |= HI_GATE_NO_RECOVERY;
    if (c->victim_target > 0.0
        && press_bw > HI_OVR_TARGET_FRAC * c->victim_target)
        gate |= HI_GATE_PRESS_OVR;

    /* ---- 9a. the path1 v3 gates (ds §5) --------------------------------- */
    if (cfg->l2f) {
        /* G1.  JUDGED ON `none` ONLY.  A conflict group legitimately turns
         * the forward into a plain L3 hit -- inwin_rd demotes the holder's M
         * to S, which is hypothesis H3 and a RESULT, not a failure -- so on
         * those cells the ratio is recorded and nothing is decided by it. */
        /* ldir (ds 2026-08-21 §5): G1 is judged under `unrel` only -- under
         * `shared` the arrival state IS the measurement (H2/H3), and the
         * ratio is recorded as fwd_frac_* instead of decided on. */
        if (c->group == HI_G_NONE && !(cfg->ldir && cfg->press_shared)
            && cfg->vcore_set != BW_VCORE_SET_OFFCORE) {
            if (!vc_net_ok || fwd_hop < HI_FWD_PER_HOP_MIN)
                gate |= HI_GATE_NO_FORWARD;
        }
        /* G2. */
        if (late_blocks > 0) gate |= HI_GATE_HOLDER_LATE;
        /* G3.  Only a PACED rung can miss a target: rung 0 parks the pool and
         * an unpaced rung has no target to miss.
         *
         * ldir rows split the two directions (2026-08-21, after the GDir
         * run's finding): a generator that cannot REACH its rung has hit a
         * physical ceiling -- an ordinary ladder endpoint, since the x axis
         * is the achieved rate -- and sets HI_GATE_SATURATED, which --strict
         * forgives; only OVER-delivery is a pacer fault and sets
         * HI_GATE_PAIR_RATE.  The p1_* rows keep both directions on one bit,
         * byte for byte (their gate_flags are data). */
        if (c->victim_target > 0.0) {
            if (press_bw > HI_PAIR_RATE_HI * c->victim_target)
                gate |= HI_GATE_PAIR_RATE;
            else if (press_bw < HI_PAIR_RATE_LO * c->victim_target)
                gate |= cfg->ldir ? HI_GATE_SATURATED : HI_GATE_PAIR_RATE;
        }
        /* The pair pool's own bug gate. */
        if (pair_torn > 0) gate |= HI_GATE_PAIR_TORN;
    }

    /* ---- 9a-bis. the GDir gates (ds 2026-08-21 §4) ---------------------- *
     * G1 (the cold-read witness) is NOT here: it is judged on the solo pass,
     * and ds §4 says it is RECORDED, never judged, in `shared` mode -- its
     * fall IS hypothesis H8, the measurement that the access stopped being a
     * GDir access at all.  G6 (self-hit) is a comparison BETWEEN two modes,
     * so it belongs to the analysis script; the per-cell half of it,
     * imc_cas_rd_per_swept, is in the row. */
    if (cfg->gdir) {
        /* G3, AND THE TWO DIRECTIONS ARE NOT THE SAME FAILURE.
         *
         * OVER target means the pacer is broken and the x coordinate is a
         * lie -- that is HI_GATE_PRESS_RATE, and --strict fails on it.
         *
         * UNDER target means the generator hit a physical ceiling, which is an
         * ordinary endpoint of a rung ladder: `unrel_wr` tops out at 53.4
         * GiB/s of line touches because a write is an RFO plus a writeback and
         * that is already 106 GiB/s at the iMC, and `shared` tops out at the
         * probe's own extent rate by construction (ds §3.3: "low just draws a
         * shorter curve").  The x axis is the ACHIEVED rate, so those cells
         * are data, not failures -- they get HI_GATE_SATURATED, the bit this
         * file has always used for exactly this and the one --strict already
         * tolerates. */
        if (c->victim_target > 0.0) {
            if (press_bw > HI_PRESS_RATE_HI * c->victim_target)
                gate |= HI_GATE_PRESS_RATE;
            else if (press_bw < HI_PRESS_RATE_LO * c->victim_target)
                gate |= HI_GATE_SATURATED;
        }
        /* G4: the mode did what its name says. */
        if (cfg->press_shared) {
            if (c->victim_target != 0.0 && press_cover <= 0.0)
                gate |= HI_GATE_COVER;
        } else if (press_cover != 0.0) {
            gate |= HI_GATE_COVER;
        }
        /* G2. */
        if (press_late > 0) gate |= HI_GATE_PRESS_LATE;
        /* The at-most-once bug gate (hi_press.h).  Never expected to fire. */
        if (press_dup > 0)  gate |= HI_GATE_PRESS_DUP;
    }

    /* ---- 9b. counter nets over [t0,t1] (ds §6) --------------------------- *
     * cha_net_ok / imc_net_ok require BOTH ends of the bracket to have
     * succeeded -- a counter that opened but then failed one read is exactly
     * as untrustworthy as one that never opened, so it gets the same empty
     * column rather than a delta against a stale value. */
    int      cha_net_ok = cha_ok0 && cha_ok1;
    int      imc_net_ok = co_imc_ok0 && co_imc_ok1;
    uint64_t s0e_net[PLAT_CHA_SAMPLER_MAX_EVENTS];
    uint64_t s1e_net[PLAT_CHA_SAMPLER_MAX_EVENTS];
    /* MASK THE DIFFERENCE, NEVER THE OPERANDS.  CHA counter read-back on this
     * Sapphire Rapids part carries garbage above bit 47
     * (include/platform/plat_pmon_cha.h:20-26): one glitched read puts ~2^55
     * into a column whose true value is ~1e12.  plat_cha_sampler_read_now()
     * hands back an UNMASKED 34-CHA SUM, so the mask has to happen here --
     * and it has to land on the delta, not on cha0/cha1.  A 34-CHA sum runs
     * up to ~2^53, so masking the operands would return a huge wrong number
     * whenever the running sum crosses a 2^48 boundary between the two reads,
     * while masking the delta is correct for any true net below 2^48.
     * Same rule, and the same reason, as plat_cha_delta().
     * Do not "simplify" this away: eight of the nine hand-copied CHA blocks
     * this repo once carried were missing exactly this mask. */
    for (int i = 0; i < PLAT_CHA_SAMPLER_MAX_EVENTS; i++) {
        s0e_net[i] = cha_net_ok
                   ? ((cha1[0][i] - cha0[0][i]) & 0x0000FFFFFFFFFFFFULL) : 0;
        s1e_net[i] = cha_net_ok
                   ? ((cha1[1][i] - cha0[1][i]) & 0x0000FFFFFFFFFFFFULL) : 0;
    }
    uint64_t imc_rd_net = imc_net_ok ? co_imc1.cas_read  - co_imc0.cas_read  : 0;
    uint64_t imc_wr_net = imc_net_ok ? co_imc1.cas_write - co_imc0.cas_write : 0;
    double   imc_rd_gib = imc_net_ok
        ? (double)imc_rd_net * (double)HI_LINE / (double)(1ULL << 30) : 0.0;
    double   imc_wr_gib = imc_net_ok
        ? (double)imc_wr_net * (double)HI_LINE / (double)(1ULL << 30) : 0.0;

    char s0e_s[PLAT_CHA_SAMPLER_MAX_EVENTS][32], s1e_s[PLAT_CHA_SAMPLER_MAX_EVENTS][32];
    char imc_rd_s[32], imc_wr_s[32];
    for (int i = 0; i < PLAT_CHA_SAMPLER_MAX_EVENTS; i++) {
        if (cha_net_ok) snprintf(s0e_s[i], sizeof(s0e_s[i]), "%" PRIu64, s0e_net[i]);
        else            s0e_s[i][0] = '\0';
        if (cha_net_ok) snprintf(s1e_s[i], sizeof(s1e_s[i]), "%" PRIu64, s1e_net[i]);
        else            s1e_s[i][0] = '\0';
    }
    if (imc_net_ok) {
        snprintf(imc_rd_s, sizeof(imc_rd_s), "%.6f", imc_rd_gib);
        snprintf(imc_wr_s, sizeof(imc_wr_s), "%.6f", imc_wr_gib);
    } else {
        imc_rd_s[0] = imc_wr_s[0] = '\0';
    }

    /* ds §6 witness, --row h_hdm: the iMC never sees HDM traffic (imc_net_ok
     * is always 0 there -- bw_imc_open() fails cleanly for the device's HDM
     * node), so the substitute is "did any TOR_DRD insert land on the HDM
     * home socket (s1) at all" -- slot 1 is the inserts half of every
     * BW_PMON_GROUPS residency pair (occupancy in 0, inserts in 1; see
     * host_bw_lat_probe.c:798-802).  Only meaningful for --cha-group
     * tor_drd; with snoop selected the raw log says N/A rather than reusing
     * a slot that means something else. */
    int hdm_witness_reached = 0, hdm_witness_ok = 0;
    if (strcmp(cfg->row, "h_hdm") == 0 && cha_net_ok
        && cfg->cha_gid == BW_PMON_TOR_DRD) {
        hdm_witness_ok      = 1;
        hdm_witness_reached = s1e_net[1] > 0;
        if (!hdm_witness_reached)
            plat_report_say(e->ctx->rep,
                "[cell %4d] WARN: h_hdm witness TOR_DRD inserts (s1_e1) == 0 "
                "-- this cell may not have reached device HDM at all\n",
                c->cell_seq);
    }

    /* ---- 9c. the path1 v3 columns, EMPTY on every other row ------------- *
     * Empty, never 0: there is no holder pool and no pair pool on an h_* row,
     * and a measured 0 would say there was one that did nothing. */
    char fwd_s[32], late_s[32], share_s[32], pbw_s[32], pstall_s[32];
    char vset_s[24], vce_s[4][24];
    if (cfg->l2f) {
        if (fwd_hop >= 0.0) snprintf(fwd_s, sizeof(fwd_s), "%.4f", fwd_hop);
        else                fwd_s[0] = '\0';
        snprintf(late_s,  sizeof(late_s),  "%" PRIu64, late_blocks);
        snprintf(share_s, sizeof(share_s), "%.1f", cfg->holder_share_kib);
        if (pair_bw >= 0.0) {
            snprintf(pbw_s,    sizeof(pbw_s),    "%.4f", pair_bw);
            snprintf(pstall_s, sizeof(pstall_s), "%.4f", pair_stall);
        } else {
            pbw_s[0] = pstall_s[0] = '\0';
        }
        snprintf(vset_s, sizeof(vset_s), "%s", vcore_set_name(cfg->vcore_set));
        for (int i = 0; i < 4; i++) {
            if (vc_net_ok) snprintf(vce_s[i], sizeof(vce_s[i]), "%" PRIu64,
                                    vce[i]);
            else           vce_s[i][0] = '\0';
        }
    } else {
        fwd_s[0] = late_s[0] = share_s[0] = '\0';
        pbw_s[0] = pstall_s[0] = vset_s[0] = '\0';
        for (int i = 0; i < 4; i++) vce_s[i][0] = '\0';
    }

    /* ---- 9d. the ldir quantities (ds 2026-08-21 §5, §7) ------------------ */
    double   ld_cover = -1.0, ld_cover_an = -1.0, ld_probe_bw = 0.0;
    double   ld_frac_fwd = -1.0, ld_frac_none = -1.0, ld_frac_dram = -1.0;
    double   ld_cas_op = -1.0, ld_cas_swept = -1.0, ld_selfhit = -1.0;
    uint64_t ld_cover_blocks = 0, ld_skipped = 0, ld_lv[4] = {0, 0, 0, 0};
    char     selfhit_s[32];
    if (cfg->ldir && e->pair && window_s > 0.0) {
        uint64_t cl = q1.cover_lines - q0.cover_lines;
        uint64_t cb = q1.cover_blocks - q0.cover_blocks;
        uint64_t pl = q1.consumer_lines - q0.consumer_lines;
        ld_cover_blocks = cb;
        ld_skipped      = q1.shared_skipped - q0.shared_skipped;
        /* `unrel` never walks the extent: a MEASURED zero (G4 judges it),
         * and the retire thread does not even exist in pair mode. */
        ld_cover    = cfg->press_shared ? hi_cover_frac(cl, cb) : 0.0;
        ld_cover_an = cfg->press_shared
                    ? hi_cover_analytic(pl, cb * HI_LINES_PER_BLOCK) : 0.0;
        ld_probe_bw = (double)samples * (double)cfg->hops * (double)HI_LINE
                    / window_s / (double)(1ULL << 30);
        /* The consumers' self-hit fraction (plan, after the GDir session's
         * 2026-08-21 finding): under BW_VCORE_SET_LEVELS the four slots are
         * L1_HIT / L2_HIT / L3_HIT / L3_MISS retired loads on the consumer
         * cpus, and a cross-core forward lands in NONE of them.  The
         * self-hit that matters is L2_HIT over the consumers' touches: an S
         * copy a consumer kept from an earlier touch and re-read before the
         * holder re-dirtied it.  L1_HIT is NOT usable -- it counts every
         * retired load on those cores, and the pacing loop, the cover bitmap
         * and the cursor read dominate it (smoke 2026-08-21: 11.2e9 L1 hits
         * against 3.35e8 touches); a window re-touch while the line is still
         * in L1 is < 1 % by size (768 L1 lines against 65536 in the window)
         * and is folded into that noise.  Loads only: N/A on a `wr` cell. */
        if (lv_ok0 && lv_ok1) {
            ld_lv[0] = lv1.l1d_pending      - lv0.l1d_pending;
            ld_lv[1] = lv1.offc_outstanding - lv0.offc_outstanding;
            ld_lv[2] = lv1.core_clk         - lv0.core_clk;
            ld_lv[3] = lv1.stall_l3_miss    - lv0.stall_l3_miss;
            if (pl > 0 && c->press_op != HI_PRESS_OP_WR && c->victim_target != 0.0)
                ld_selfhit = (double)ld_lv[1] / (double)pl;
        }
    }
    if (cfg->ldir && vc_net_ok && samples > 0) {
        double loads = (double)samples * (double)cfg->hops;
        /* Three buckets over LOADS (plan D8), so fwd_frac_fwd == fwd_per_hop
         * on Intra-C and fwd_per_hop == fwd_frac_fwd + fwd_frac_none on
         * Inter-C.  xsnp: fwd = XSNP_FWD, none = XSNP_NO_FWD + XSNP_NONE
         * (served on-package without a HitM forward), dram = L3_MISS.
         * remote: fwd = REMOTE_HITM, none = REMOTE_FWD (a CLEAN forward from
         * the far socket -- the demoted case, ds §5's Inter-C reading trap),
         * dram = REMOTE_DRAM. */
        if (cfg->vcore_set == BW_VCORE_SET_REMOTE) {
            ld_frac_fwd  = (double)vce[0] / loads;
            ld_frac_none = (double)vce[1] / loads;
            ld_frac_dram = (double)vce[2] / loads;
        } else {
            ld_frac_fwd  = (double)vce[0] / loads;
            ld_frac_none = (double)(vce[1] + vce[2]) / loads;
            ld_frac_dram = (double)vce[3] / loads;
        }
    }
    if (cfg->ldir && imc_net_ok) {
        if (samples > 0)
            ld_cas_op = (double)imc_rd_net / ((double)samples * (double)cfg->hops);
        /* per line the HOLDER swept inside the window (first-pass lines): the
         * form path1 v3 log.md §10.4b found usable; informational on a host
         * row (ds §5 G6 is device-only). */
        uint64_t swept = kh1.covered_lines - kh0.covered_lines;
        if (swept > 0) ld_cas_swept = (double)imc_rd_net / (double)swept;
    }
    if (cfg->ldir) {
        /* G4 (ds §5), the per-cell half, with HI_GATE_COVER's meaning: the
         * mode did not do what its name says.  `unrel` must cover nothing;
         * `shared` at a non-zero rung must cover something.  The
         * monotonic half is run-level (hi_cover_order_check). */
        if (cfg->press_shared) {
            if (c->victim_target != 0.0 && ld_cover <= 0.0) gate |= HI_GATE_COVER;
        } else if (ld_cover > 0.0) {
            gate |= HI_GATE_COVER;
        }
    }
    if (cover_out) *cover_out = ld_cover;

    /* ---- 10. the row ------------------------------------------------------ */
    if (cfg->ldir) {
        /* SCHEMA 3 (hi_plan.h, shared with the GDir rows).  The two columns
         * appended past ds §7's list (press_late_blocks, press_dup_lines) are
         * the GDir pool's and stay EMPTY here; every other "not measured" is
         * empty too, never 0. */
        char cov_s[32], covan_s[32], pbw_s2[32];
        char ffwd_s[32], fnone_s[32], fdram_s[32], casop_s[32], cassw_s[32];
        char stall_s[32], covered_s[32];
        if (ld_cover >= 0.0) {
            snprintf(cov_s,   sizeof(cov_s),   "%.4f", ld_cover);
            snprintf(covan_s, sizeof(covan_s), "%.4f", ld_cover_an);
            snprintf(pbw_s2,  sizeof(pbw_s2),  "%.4f", ld_probe_bw);
        } else {
            cov_s[0] = covan_s[0] = pbw_s2[0] = '\0';
        }
        if (ld_frac_fwd >= 0.0) {
            snprintf(ffwd_s,  sizeof(ffwd_s),  "%.4f", ld_frac_fwd);
            snprintf(fnone_s, sizeof(fnone_s), "%.4f", ld_frac_none);
            snprintf(fdram_s, sizeof(fdram_s), "%.4f", ld_frac_dram);
        } else {
            ffwd_s[0] = fnone_s[0] = fdram_s[0] = '\0';
        }
        if (ld_cas_op >= 0.0) snprintf(casop_s, sizeof(casop_s), "%.4f", ld_cas_op);
        else casop_s[0] = '\0';
        if (ld_cas_swept >= 0.0) snprintf(cassw_s, sizeof(cassw_s), "%.4f", ld_cas_swept);
        else cassw_s[0] = '\0';
        if (pair_stall >= 0.0) snprintf(stall_s, sizeof(stall_s), "%.4f", pair_stall);
        else stall_s[0] = '\0';
        snprintf(covered_s, sizeof(covered_s), "%" PRIu64, kh.covered_lines);

        plat_report_csv_row(e->ctx->rep,
            "%d,%s,%s,%d,%d,"
            "%s,%s,%.3f,%.4f,%s,"
            "%s,%s,"
            "%s,%d,%.1f,%" PRIu64 ",%s,"
            "%" PRIu64 ",%" PRIu64 ",%s,"
            "%.2f,%.2f,"
            "%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,"
            "%.2f,%.2f,"
            "%s,%s,%s,%s,"
            "%s,%s,%s,%s,%s,"
            "%s,%s,%s,%s,%s,%s,%s,%s,%s,"
            "%s,%s,%s,%s,"
            "%.6f,%lld,%u,"
            ",",
            HI_SCHEMA3_VERSION, e->run_id, cfg->row, c->rep, c->cell_seq,
            cfg->press_shared ? "shared" : "unrel",
            HI_PRESS_OP_NAMES[c->press_op],
            c->victim_target, press_bw, stall_s,
            cov_s, covan_s,
            cfg->holder_redirty ? "redirty" : "once", cfg->nhcpu,
            cfg->holder_share_kib, late_blocks, covered_s,
            samples, dropped, pbw_s2,
            db.p50, db.p95,
            dc.p50, dc.p25, dc.p75, dc.p95, dc.p99, dc.mean,
            da.p50, delta,
            fwd_s, ffwd_s, fnone_s, fdram_s,
            vset_s, vce_s[0], vce_s[1], vce_s[2], vce_s[3],
            cfg->cha_group,
            s0e_s[0], s0e_s[1], s0e_s[2], s0e_s[3],
            s1e_s[0], s1e_s[1], s1e_s[2], s1e_s[3],
            imc_rd_s, imc_wr_s, casop_s, cassw_s,
            used_fr, g_pf_disabled, gate);
        goto row_done;
    }
    if (cfg->gdir) {
        /* SCHEMA 3 (hi_plan.h).  Everything the GDir rows do not have is
         * EMPTY, never 0: there is no holder pool (holder_mode is `off`, so
         * holder_share_kib / holder_late_blocks / holder_covered_lines have
         * no owner), no forwarding witness, and the streaming pool has no
         * stall fraction.  A measured 0 in any of them would claim the thing
         * existed and did nothing. */
        double probe_lines = (double)samples * (double)cfg->hops;
        double probe_bw = window_s > 0.0
                        ? probe_lines * (double)HI_LINE / window_s
                          / (double)(1ULL << 30) : 0.0;
        double press_lines_win = (double)(lines1 - lines0);
        /* The DETERMINISTIC coverage prediction: the sweep touches each line
         * at most once, so the fraction of a block it finishes is just the
         * ratio of the two rates.  (ds §4's 1 - exp(-touches/lines) is the
         * with-replacement form and does NOT apply to this sweep -- plan
         * §0.5.)  Capped at 1: above the ceiling the sweeper idles. */
        double cover_an = (cfg->press_shared && probe_lines > 0.0)
                        ? press_lines_win / probe_lines : 0.0;
        if (cover_an > 1.0) cover_an = 1.0;
        char cover_s[32], cover_an_s[32], pcov_late_s[32], pdup_s[32];
        char cas_op_s[32], cas_sw_s[32], probe_bw_s[32];
        if (cfg->press_shared) {
            snprintf(cover_s,     sizeof(cover_s),     "%.4f", press_cover);
            snprintf(cover_an_s,  sizeof(cover_an_s),  "%.4f", cover_an);
            snprintf(pcov_late_s, sizeof(pcov_late_s), "%" PRIu64, press_late);
            snprintf(pdup_s,      sizeof(pdup_s),      "%" PRIu64, press_dup);
        } else {
            /* `unrel` never walks the extent, so its coverage is a MEASURED
             * zero, not an absent one -- G4 judges it. */
            snprintf(cover_s,    sizeof(cover_s),    "0.0000");
            snprintf(cover_an_s, sizeof(cover_an_s), "0.0000");
            pcov_late_s[0] = pdup_s[0] = '\0';
        }
        if (imc_net_ok && probe_lines > 0.0)
            snprintf(cas_op_s, sizeof(cas_op_s), "%.4f",
                     (double)imc_rd_net / probe_lines);
        else cas_op_s[0] = '\0';
        /* G6's per-cell half: iMC read CAS per line the PRESSURE touched.
         * Near 1 while the pressure dominates the socket's traffic; a fall is
         * the pressure hitting its own cache instead of memory, which would
         * make the x axis a lie. */
        if (imc_net_ok && press_lines_win > 0.0)
            snprintf(cas_sw_s, sizeof(cas_sw_s), "%.4f",
                     (double)imc_rd_net / press_lines_win);
        else cas_sw_s[0] = '\0';
        snprintf(probe_bw_s, sizeof(probe_bw_s), "%.4f", probe_bw);

        plat_report_csv_row(e->ctx->rep,
            "%d,%s,%s,%d,%d,"
            "%s,%s,%.3f,%.4f,,"
            "%s,%s,"
            "%s,%d,,,,"
            "%" PRIu64 ",%" PRIu64 ",%s,"
            "%.2f,%.2f,"
            "%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,"
            "%.2f,%.2f,"
            ",,,,"
            ",,,,,"
            "%s,%s,%s,%s,%s,%s,%s,%s,%s,"
            "%s,%s,%s,%s,"
            "%.6f,%lld,%u,"
            "%s,%s",
            HI_SCHEMA3_VERSION, e->run_id, cfg->row, c->rep, c->cell_seq,
            cfg->press_shared ? "shared" : "unrel",
            cfg->press_wr ? "wr" : "rd",
            c->victim_target, press_bw,
            cover_s, cover_an_s,
            cfg->holder_mode_s, 0,
            samples, dropped, probe_bw_s,
            db.p50, db.p95,
            dc.p50, dc.p25, dc.p75, dc.p95, dc.p99, dc.mean,
            da.p50, delta,
            cfg->cha_group,
            s0e_s[0], s0e_s[1], s0e_s[2], s0e_s[3],
            s1e_s[0], s1e_s[1], s1e_s[2], s1e_s[3],
            imc_rd_s, imc_wr_s, cas_op_s, cas_sw_s,
            used_fr, g_pf_disabled, gate,
            pcov_late_s, pdup_s);
        goto row_done;
    }
    plat_report_csv_row(e->ctx->rep,
        "%d,%s,%s,%d,%d,%s,"
        "%.3f,%.4f,"
        "%.3f,%.4f,%d,"
        "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
        "%" PRIu64 ",%" PRIu64 ","
        "%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,"
        "%.2f,%.2f,%.6f,%u,%lld,"
        "%s,%s,%s,%s,%s,%s,%s,%s,%s,"
        "%s,%s,"
        "%s,%s,%s,%s,%s,"
        "%s,%s,%s,%s,%s",
        HI_SCHEMA_VERSION, e->run_id, cfg->row, c->rep, c->cell_seq,
        HI_GROUP_NAMES[c->group],
        c->victim_target, press_bw,
        c->interf_target, interf_bw,
        c->group == HI_G_NONE ? 0 : cfg->interf_threads,
        d_iters, d_skipped, d_covered, kf.overruns,
        samples, dropped,
        db.p50, db.p95, dc.p50, dc.p95, dc.p99, dc.mean,
        da.p50, delta, used_fr, gate, g_pf_disabled,
        cfg->cha_group,
        s0e_s[0], s0e_s[1], s0e_s[2], s0e_s[3],
        s1e_s[0], s1e_s[1], s1e_s[2], s1e_s[3],
        imc_rd_s, imc_wr_s,
        fwd_s, late_s, share_s, pbw_s, pstall_s,
        vset_s, vce_s[0], vce_s[1], vce_s[2], vce_s[3]);

row_done:
    /* ---- 11. the raw log ------------------------------------------------ */
    utc_now(ended, sizeof(ended));
    if (lf) {
        fprintf(lf, "ended=%s rc=%d gate=0x%x pf_0x1a4=0x%llx\n",
                ended, rc, gate, (unsigned long long)g_pf_disabled);
        fprintf(lf, "reset_s=%.2f window_s=%.3f\n", t_reset, window_s);
        fprintf(lf, "solo_before p50=%.1f p95=%.1f p99=%.1f mean=%.1f n=%llu\n",
                db.p50, db.p95, db.p99, db.mean, (unsigned long long)db.n);
        fprintf(lf, "co_run      p50=%.1f p95=%.1f p99=%.1f mean=%.1f n=%llu "
                "dropped=%llu buf_full=%d\n",
                dc.p50, dc.p95, dc.p99, dc.mean, (unsigned long long)samples,
                (unsigned long long)dropped, buf_full);
        fprintf(lf, "recovery    p50=%.1f p95=%.1f p99=%.1f mean=%.1f n=%llu\n",
                da.p50, da.p95, da.p99, da.mean, (unsigned long long)da.n);
        fprintf(lf, "delta_p50=%.1f ns (co - solo_before, same cell)\n", delta);
        fprintf(lf, "extent lines_walked=%llu final_block=%llu/%llu used=%.4f "
                "exhausted=%d\n", (unsigned long long)v->lines_walked,
                (unsigned long long)final_block,
                (unsigned long long)cfg->extent_blocks, used_fr, exhausted);
        fprintf(lf, "interf window: iters=%llu skipped=%llu covered=%llu "
                "achieved=%.3f GiB/s (target %s, %d threads)\n",
                (unsigned long long)d_iters, (unsigned long long)d_skipped,
                (unsigned long long)d_covered, interf_bw,
                target_str(it_s, sizeof(it_s), c->interf_target),
                c->group == HI_G_NONE ? 0 : cfg->interf_threads);
        fprintf(lf, "interf cell total: iters=%llu skipped=%llu covered=%llu "
                "overruns=%llu done_block=%llu\n",
                (unsigned long long)kf.iters, (unsigned long long)kf.skipped,
                (unsigned long long)kf.covered_lines,
                (unsigned long long)kf.overruns,
                (unsigned long long)kf.done_block);
        fprintf(lf, "pressure achieved=%.3f GiB/s cov=%.4f bins=%d bytes=%llu "
                "(target %s)\n", press_bw, bin_cov, nbins,
                (unsigned long long)(lines1 - lines0) * HI_LINE,
                target_str(vt_s, sizeof(vt_s), c->victim_target));
        if (cfg->l2f) {
            fprintf(lf, "holder pool: %d threads, share %.1f KiB each, "
                    "iters=%llu covered=%llu overruns=%llu done_block=%llu; "
                    "probe late_blocks=%llu (ds §5 G2 wants 0)\n",
                    cfg->nhcpu, cfg->holder_share_kib,
                    (unsigned long long)kh.iters,
                    (unsigned long long)kh.covered_lines,
                    (unsigned long long)kh.overruns,
                    (unsigned long long)kh.done_block,
                    (unsigned long long)late_blocks);
            fprintf(lf, "pair pool: %d pairs, achieved=%.3f GiB/s stall=%.4f "
                    "fills=%llu passes=%llu torn=%llu (ds §5 G3 band "
                    "[%.2f, %.2f] of target)\n",
                    e->pair ? e->pair->npairs : 0, pair_bw, pair_stall,
                    (unsigned long long)(q1.fills   - q0.fills),
                    (unsigned long long)(q1.passes  - q0.passes),
                    (unsigned long long)pair_torn,
                    HI_PAIR_RATE_LO, HI_PAIR_RATE_HI);
            if (vc_net_ok)
                fprintf(lf, "vcore[%s] net over [t0,t1]: e0=%" PRIu64 " e1=%"
                        PRIu64 " e2=%" PRIu64 " e3=%" PRIu64 "; fwd/hop=%.4f "
                        "over %llu loads (ds §5 G1 wants >= %.2f on `none`)\n",
                        vset_s, vce[0], vce[1], vce[2], vce[3], fwd_hop,
                        (unsigned long long)(samples * (uint64_t)cfg->hops),
                        HI_FWD_PER_HOP_MIN);
            else
                fprintf(lf, "vcore[%s] net over [t0,t1]: unavailable "
                        "(bw_vcore_open failed or a read failed) -- the "
                        "forwarding witness cannot be computed\n", vset_s);
        }
        if (cfg->ldir) {
            fprintf(lf, "ldir: press_mode=%s press_op=%s holder_mode=%s "
                    "cover=%.4f analytic=%.4f retired_blocks=%llu "
                    "skipped=%llu probe_bw=%.4f GiB/s (ds §5 G4)\n",
                    cfg->press_shared ? "shared" : "unrel",
                    HI_PRESS_OP_NAMES[c->press_op],
                    cfg->holder_redirty ? "redirty" : "once",
                    ld_cover, ld_cover_an, (unsigned long long)ld_cover_blocks,
                    (unsigned long long)ld_skipped, ld_probe_bw);
            if (ld_frac_fwd >= 0.0)
                fprintf(lf, "ldir: fwd fractions over loads: fwd=%.4f none=%.4f "
                        "dram=%.4f (%s set; ds §5 arrival mixture)\n",
                        ld_frac_fwd, ld_frac_none, ld_frac_dram, vset_s);
            if (lv_ok0 && lv_ok1)
                fprintf(lf, "ldir: consumer loads by level (LEVELS set, %d cpus): "
                        "l1_hit=%llu (bookkeeping-dominated) l2_hit=%llu "
                        "l3_hit=%llu l3_miss=%llu; self-hit fraction of x "
                        "(l2_hit / touches) = %s\n",
                        e->pair ? e->pair->npairs : 0,
                        (unsigned long long)ld_lv[0], (unsigned long long)ld_lv[1],
                        (unsigned long long)ld_lv[2], (unsigned long long)ld_lv[3],
                        ld_selfhit >= 0.0 ? (snprintf(selfhit_s, sizeof(selfhit_s),
                                                      "%.4f", ld_selfhit), selfhit_s)
                                          : "N/A (wr cell or rung 0)");
            else
                fprintf(lf, "ldir: consumer level witness unavailable\n");
            if (ld_cas_op >= 0.0)
                fprintf(lf, "ldir: imc cas_rd per probe hop=%.4f per holder-swept "
                        "line=%.4f (informational on a host row)\n",
                        ld_cas_op, ld_cas_swept);
        }
        fprintf(lf, "pressure bins_gib_s:");
        for (int i = 0; i < nbins; i++) fprintf(lf, " %.2f", bins[i]);
        fprintf(lf, "\n");
        if (cha_net_ok)
            fprintf(lf, "cha[%s] net over [t0,t1]: s0 e0=%" PRIu64 " e1=%"
                    PRIu64 " e2=%" PRIu64 " e3=%" PRIu64 "; s1 e0=%" PRIu64
                    " e1=%" PRIu64 " e2=%" PRIu64 " e3=%" PRIu64 "\n",
                    cfg->cha_group, s0e_net[0], s0e_net[1], s0e_net[2],
                    s0e_net[3], s1e_net[0], s1e_net[1], s1e_net[2],
                    s1e_net[3]);
        else
            fprintf(lf, "cha[%s] net over [t0,t1]: unavailable (sampler "
                    "failed to open or a read failed)\n", cfg->cha_group);
        if (imc_net_ok)
            fprintf(lf, "imc (mem_node %d) net over [t0,t1]: cas_rd=%" PRIu64
                    " (%.4f GiB) cas_wr=%" PRIu64 " (%.4f GiB)\n",
                    cfg->mem_node, imc_rd_net, imc_rd_gib, imc_wr_net,
                    imc_wr_gib);
        else
            fprintf(lf, "imc (mem_node %d) net over [t0,t1]: unavailable "
                    "(bw_imc_open failed -- expected for --row h_hdm, the "
                    "iMC does not see HDM traffic)\n", cfg->mem_node);
        if (strcmp(cfg->row, "h_hdm") == 0)
            fprintf(lf, "witness h_hdm: %s\n",
                    hdm_witness_ok
                        ? (hdm_witness_reached
                               ? "TOR_DRD inserts (s1_e1) > 0 -- ok"
                               : "TOR_DRD inserts (s1_e1) == 0 -- WARN")
                        : (cfg->cha_gid == BW_PMON_TOR_DRD
                               ? "N/A (cha sampler unavailable)"
                               : "N/A (needs --cha-group tor_drd, this run "
                                 "used snoop -- ds §6 substitute not "
                                 "computable)"));
        fflush(lf);
    }

    /* The ds §6 witness, into report.txt too, not just the raw log: whichever
     * one applies to this --row (DRAM rows: solo cas/hop; h_hdm: TOR_DRD
     * inserts substitute), empty when neither applies (e.g. --cha-group
     * snoop on an h_hdm run). */
    char witness_s[64] = "";
    if (hi_row_is_dram(cfg->row) && solo_cas_per_hop >= 0.0)
        snprintf(witness_s, sizeof(witness_s), " cas/hop=%.2f%s",
                 solo_cas_per_hop,
                 solo_cas_per_hop < HI_SHALLOW_CAS_HOP ? "!" : "");
    else if (strcmp(cfg->row, "h_hdm") == 0 && hdm_witness_ok)
        snprintf(witness_s, sizeof(witness_s), " tor_ins=%s",
                 hdm_witness_reached ? "ok" : "0!");

    /* plat_report_say, not printf: the sweep's progress is part of the run
     * artifact (report.txt), not just terminal scrollback. */
    char l2f_s[160] = "";
    if (cfg->ldir)
        snprintf(l2f_s, sizeof(l2f_s), " %s/%s pbw=%.2f cover=%.3f "
                 "frac=%.2f/%.2f/%.2f self=%.3f late=%llu",
                 cfg->press_shared ? "shared" : "unrel",
                 HI_PRESS_OP_NAMES[c->press_op], pair_bw, ld_cover,
                 ld_frac_fwd, ld_frac_none, ld_frac_dram, ld_selfhit,
                 (unsigned long long)late_blocks);
    else if (cfg->l2f)
        snprintf(l2f_s, sizeof(l2f_s), " pbw=%.2f fwd/hop=%.2f late=%llu",
                 pair_bw, fwd_hop,
                 (unsigned long long)late_blocks);
    plat_report_say(e->ctx->rep,
           "[cell %4d] rep%d %-9s vt=%-7s it=%-7s ibw=%6.2f p50 %7.1f -> %7.1f "
           "(%+7.1f) rec %7.1f n=%llu gate=0x%x%s%s\n",
           c->cell_seq, c->rep, HI_GROUP_NAMES[c->group],
           target_str(vt_s, sizeof(vt_s), c->victim_target),
           target_str(it_s, sizeof(it_s), c->interf_target),
           interf_bw, db.p50, dc.p50, delta, da.p50,
           (unsigned long long)samples, gate, witness_s, l2f_s);
    fflush(stdout);
    }

done:
    v->holder = NULL;
    if (have_hold) hi_interf_stop(&hold);
    if (have_pool) hi_interf_stop(&pool);
    hip_park(e->pctl, e->pw, e->npw);
    if (e->pair) hi_pair_park(e->pair);
    if (lf) fflush(lf);
    *gate_out = gate;
    /* ds §5 G5 needs the co-run p50 of every cell of a (group, rungs) triple
     * to compare its three repetitions against each other; a cell cannot see
     * its siblings, so the sweep collects them.  0 on a failed cell, which
     * hi_spread_check() then skips. */
    if (co_p50_out) *co_p50_out = (rc == 0) ? dc.p50 : 0.0;
    if (cover_out && rc != 0) *cover_out = -1.0;
    return rc;
}

/* ================================================================== *
 *  ldir_sf_busy: the aimed-pressure rows                              *
 *  Spec: doc/specs/2026-08-21-ldir-sf-busy-ds.zh.md                   *
 * ================================================================== */

/* Hammer iterations per sampled line in the G7 purity check.  64 left 1-3
 * lines per 256 unlocalized on an otherwise quiet box (2026-08-22); the
 * hammer's clarity gate wants the winner at >= k/4 and >= 2x the runner-up,
 * so more iterations buy a more decisive argmax.  128 costs ~0.2 s over a
 * whole calibration. */
#define HI_SFB_HAMMER_K 128
/* How much of a purity sample may go unlocalized before the INSTRUMENT is the
 * problem.  Below this it is ordinary noise and the purity is computed over
 * the rest; above it, the answer is not "the list is impure", it is "this box
 * cannot be measured right now". */
#define HI_SFB_UNDECIDED_MAX 0.05

/* ds §5.1: which PMON group a pass programs.  Pass 1 is three groups because
 * the probe's request enters CHA X through a different INGRESS QUEUE
 * depending on who issues it, and each queue has its own encoding:
 *
 *   the probe is a core of the CHA's own socket   -> IRQ
 *   the probe's request arrived over UPI          -> RRQ   (the home side of
 *                                                           a cross-socket row)
 *   the probe is the CXL device                   -> PRQ   (device rows)
 *
 * --ingress-side picks which HOP a cross-socket row watches: `home` (the
 * default) is CHA X itself, where the snoop filter under test lives; `req` is
 * the requester-side CHA X', which the probe's core enters through IRQ.  One
 * group cannot be both, so a run that wants both hops runs the row twice --
 * and the CSV says which one it holds, because chaXreq_* is filled only on
 * the `req` side (ds §7: those columns are non-empty on the cross-socket rows
 * only). */
/* Which ingress queue the probe's requests arrive on at the CHA being read.
 * ONE decision, made once, because passes 1, 2 and 3 all need it: the ingress
 * counters, the structural reject reasons and the credit reject reasons are
 * all per-queue events on this part (bw_pmon.c: the queue-agnostic
 * RxC_REQ_Q*_RETRY events read 0 against 780 M real rejects). */
typedef enum { SFB_Q_IRQ = 0, SFB_Q_PRQ, SFB_Q_RRQ, SFB_Q_N } sfb_q_t;

/* Same order and same values as hi_sfb.h's hi_sfb_q_t, which the unit test
 * pins -- the two enums are cast into each other. */
static const char *const SFB_Q_NAMES[SFB_Q_N] = { "IRQ", "PRQ", "RRQ" };

static sfb_q_t sfb_queue(const cfg_t *cfg)
{
    /* The home side of a cross-socket row is reached over UPI whoever the
     * requester is; on the requester's own socket a core arrives through IRQ
     * and the CXL device through PRQ (ds §5.1). */
    if (cfg->home_sock != cfg->req_sock && !cfg->req_side) return SFB_Q_RRQ;
    return cfg->sfb_dev ? SFB_Q_PRQ : SFB_Q_IRQ;
}

/* Which queue PASS 5 counts, or -1 when this line does not need one.
 *
 * Pass 5 is the PRESSURE's witness (hi_sfb.h's hi_sfb_witness_q).  Pass 1
 * spends all four of CHA X's counters on the queue the PROBE arrives on, and
 * on three of the eight host lines -- and on every device row carrying a host
 * pressure -- the pressure arrives on the other one, so G8 and G10 cannot see
 * it at any rung.  One group cannot count both queues (eight counters, four
 * slots), so the answer is a second ingress group at the same CHAs.
 *
 * v2 ADDS A WHOLE CLASS (ds §5.2): on `sfb_intraC` the probe is a host core on
 * IRQ and a device pressure arrives on PRQ, so that line takes pass 5 -- and
 * it is also where G14 reads its insert-per-op ratio from. */
static int sfb_witness_q(const cfg_t *cfg)
{
    return hi_sfb_witness_q(cfg->press_sf, cfg->press_own, cfg->press_site,
                            (hi_sfb_q_t)sfb_queue(cfg));
}

/* Which QUEUE FLAVOUR pass 11 takes.  It is the only census pass with two, and
 * it follows the BUSY queue rather than the probe's: the pass exists to A/B an
 * undocumented ingress-occupancy umask (ds §4.7), and an A/B needs traffic on
 * the queue it is testing.  On the host lines the pool hammers the IRQ; on
 * ds §6.1's B4 the device pressure arrives on the PRQ, and the ds gives that
 * line "pass 11 in its PRQ flavour" for exactly this reason. */
static int sfb_occ_undoc_group(const cfg_t *cfg)
{
    const int wq = sfb_witness_q(cfg);
    if (wq == SFB_Q_PRQ || sfb_queue(cfg) == SFB_Q_PRQ)
        return BW_PMON_SFB_RXC_OCC_PRQ;
    return BW_PMON_SFB_RXC_OCC_IRQ;
}

static int sfb_pass_group(const cfg_t *cfg, int pass)
{
    static const int G[SFB_Q_N][4] = {
        { BW_PMON_SFB_INGRESS_IRQ, BW_PMON_SFB_REASON_IRQ,
          BW_PMON_SFB_CREDIT_IRQ,  BW_PMON_SFB_SF_STATE },
        { BW_PMON_SFB_INGRESS_PRQ, BW_PMON_SFB_REASON_PRQ,
          BW_PMON_SFB_CREDIT_PRQ,  BW_PMON_SFB_SF_STATE },
        { BW_PMON_SFB_INGRESS_RRQ, BW_PMON_SFB_REASON_RRQ,
          BW_PMON_SFB_CREDIT_RRQ,  BW_PMON_SFB_SF_STATE },
    };
    /* Pass 5 reuses pass 1's INGRESS group, aimed at the other queue.  Same
     * four events, same two CHAs, a different filter -- so the insert slot it
     * publishes is directly comparable with pass 1's, which is what makes
     * "X versus Y in one window" still true for G8 and G10. */
    if (pass == 5) {
        int q = sfb_witness_q(cfg);
        return q < 0 ? -1 : G[q][0];
    }
    if (pass >= 1 && pass <= 4) return G[sfb_queue(cfg)][pass - 1];
    /* ---- the v2.3 census (ds 2026-08-25 update §5) -----------------------
     * Every pass from 6 up maps to ONE group, which is the point of the census
     * being queue-agnostic: pass 1-4 had to be told who issued the probe's
     * request because they count the queue it arrives on, while these count
     * the CHA's own internals, the mesh stop, or the home side of a remote
     * read.  Pass 11 is the single exception and gets its own picker above. */
    if (pass == 11) return sfb_occ_undoc_group(cfg);
    switch (pass) {
    case 6:  return BW_PMON_SFB_OWN_TOR;
    case 7:  return BW_PMON_SFB_OWN_REJ;
    case 8:  return BW_PMON_SFB_OWN_PRESS;
    case 9:  return BW_PMON_SFB_ISMQ;
    case 10: return BW_PMON_SFB_RETRYQ;
    case 12: return BW_PMON_SFB_TOR_CLASS;
    case 13: return BW_PMON_SFB_TOR_EVICT;
    case 14: return BW_PMON_SFB_TORQ_REMOTE2;
    case 15: return BW_PMON_SFB_SNOOP2;
    case 16: return BW_PMON_SFB_HA_MISC;
    case 17: return BW_PMON_SFB_CMS_RX_AD;
    case 18: return BW_PMON_SFB_CMS_RX_BL;
    case 19: return BW_PMON_SFB_CMS_RX_IVAK;
    case 20: return BW_PMON_SFB_CMS_TX_H;
    case 21: return BW_PMON_SFB_CMS_TX_V;
    case 22: return BW_PMON_SFB_CMS_TX_BL;
    case 23: return BW_PMON_SFB_CMS_BOUNCE;
    case 24: return BW_PMON_SFB_CMS_INUSE;
    case 25: return BW_PMON_SFB_CMS_INUSE_IVAK;
    case 26: return BW_PMON_SFB_CMS_DISTRESS;
    case 27: return BW_PMON_SFB_CMS_CRD;
    case 28: return BW_PMON_SFB_CMS_ORDER;
    case 29: return BW_PMON_SFB_RRQ_OPC_CUR;
    case 30: return BW_PMON_SFB_RRQ_OPC_DATA;
    case 31: return BW_PMON_SFB_RRQ_OPC_MIG;
    case 32: return BW_PMON_SFB_HOME_SERVE;
    case 33: return BW_PMON_SFB_HOME_WB;
    case 34: return BW_PMON_SFB_HOME_GO;
    case 35: return BW_PMON_SFB_CMS_SLOT_AB;
    /* v2.4, the egress patch (ds 2026-08-26 §3.1, §3.2).  Both are
     * queue-agnostic like the rest of the census: 36 counts what home DID
     * with the read, 37 names the vertical CMS agent a core injects on. */
    case 36: return BW_PMON_SFB_HOME_PATH;
    case 37: return BW_PMON_SFB_CMS_TX_V_AG;
    /* v2.4 patch two (egress ds §13.2): the probe's own wait in CHA X's IRQ,
     * before its TOR entry exists.  tid = probe, like passes 6 and 7. */
    case 38: return BW_PMON_SFB_OWN_IRQ_OCC;
    /* v2.5, the attribution split (attribution ds §3.2).  All four lead with
     * TOR_OCCUPANCY.RRQ and carry no opcode filter, so they are legal on
     * either hop and are not census passes. */
    case 39: return BW_PMON_SFB_RESP_A;
    case 40: return BW_PMON_SFB_RESP_B;
    case 41: return BW_PMON_SFB_OSB;
    case 42: return BW_PMON_SFB_HITME;
    /* ---- v2.5, the queue census (qcensus plan §4).  Passes 43..87, one
     * queue x one kind of counter each, all of them 32-tile censuses.  50 is
     * deliberately absent: pass 14 IS the RRQ TOR group. */
    case 43: return BW_PMON_SFB_Q_IRQ;
    case 44: return BW_PMON_SFB_Q_IRQ_TOR;
    case 45: return BW_PMON_SFB_Q_PRQ;
    case 46: return BW_PMON_SFB_Q_PRQ_TOR;
    case 47: return BW_PMON_SFB_Q_IPQ;
    case 48: return BW_PMON_SFB_Q_IPQ_TOR;
    case 49: return BW_PMON_SFB_Q_RRQ;
    case 51: return BW_PMON_SFB_Q_WBQ;
    case 52: return BW_PMON_SFB_Q_WBQ_TOR;
    case 53: return BW_PMON_SFB_Q_TOR_ALL;
    case 54: return BW_PMON_SFB_Q_SF_STATE;
    case 55: return BW_PMON_SFB_Q_IRQ_REJ1A;
    case 56: return BW_PMON_SFB_Q_IRQ_REJ1B;
    case 57: return BW_PMON_SFB_Q_IRQ_REJ0A;
    case 58: return BW_PMON_SFB_Q_IRQ_REJ0B;
    case 59: return BW_PMON_SFB_Q_PRQ_REJ1A;
    case 60: return BW_PMON_SFB_Q_PRQ_REJ1B;
    case 61: return BW_PMON_SFB_Q_PRQ_REJ0A;
    case 62: return BW_PMON_SFB_Q_PRQ_REJ0B;
    case 63: return BW_PMON_SFB_Q_IPQ_REJ1A;
    case 64: return BW_PMON_SFB_Q_IPQ_REJ1B;
    case 65: return BW_PMON_SFB_Q_IPQ_REJ0A;
    case 66: return BW_PMON_SFB_Q_IPQ_REJ0B;
    case 67: return BW_PMON_SFB_Q_RRQ_REJ1A;
    case 68: return BW_PMON_SFB_Q_RRQ_REJ1B;
    case 69: return BW_PMON_SFB_Q_RRQ_REJ0A;
    case 70: return BW_PMON_SFB_Q_RRQ_REJ0B;
    case 71: return BW_PMON_SFB_Q_WBQ_REJ1A;
    case 72: return BW_PMON_SFB_Q_WBQ_REJ1B;
    case 73: return BW_PMON_SFB_Q_WBQ_REJ0A;
    case 74: return BW_PMON_SFB_Q_WBQ_REJ0B;
    case 75: return BW_PMON_SFB_Q_ISMQ_REJ0A;
    case 76: return BW_PMON_SFB_Q_ISMQ_REJ0B;
    case 77: return BW_PMON_SFB_Q_ISMQ_RETRY0A;
    case 78: return BW_PMON_SFB_Q_ISMQ_RETRY0B;
    case 79: return BW_PMON_SFB_Q_ISMQ_SET1;
    case 80: return BW_PMON_SFB_Q_REQQ_RETRY0A;
    case 81: return BW_PMON_SFB_Q_REQQ_RETRY0B;
    case 82: return BW_PMON_SFB_Q_REQQ_RETRY1A;
    case 83: return BW_PMON_SFB_Q_REQQ_RETRY1B;
    case 84: return BW_PMON_SFB_Q_OTHER_RETRY0A;
    case 85: return BW_PMON_SFB_Q_OTHER_RETRY0B;
    case 86: return BW_PMON_SFB_Q_OTHER_RETRY1A;
    case 87: return BW_PMON_SFB_Q_OTHER_RETRY1B;
    default: return -1;
    }
}

/* The FILTER0 tid this pass needs, or PLAT_CHA_TID_OFF.
 *
 * THE ROLE COMES FROM THE GROUP, THE CPU FROM THE CONFIG.  bw_pmon knows a
 * pass wants "the probe's core" but cannot know which cpu that is; only this
 * probe does.  The cpu is turned into the CHA's own core-ID with sysfs
 * `core_id` (plat_cpu_core_id), which is SOCKET-SCOPED -- cpu 4 and cpu 36
 * both report 4 on this machine, which is the granularity FILTER0 wants
 * because each socket's CHAs only ever see their own cores.  Whether that id
 * is the id the CHA means is gate U10 on the rig, not an assumption here.
 *
 * The thread is always 0: this experiment never places a thread on an SMT
 * sibling, so filtering thread 0 of the core is the same set of requests as
 * filtering the core, and it keeps the tid a single value. */
static int sfb_pass_tid(const cfg_t *cfg, int group, int *cpu_out)
{
    if (cpu_out) *cpu_out = -1;
    int cpu = -1;
    switch (bw_pmon_sfb_tid_role((bw_pmon_group_t)group)) {
    case BW_PMON_TID_PROBE: cpu = cfg->victim_cpu;   break;
    case BW_PMON_TID_PRESS: cpu = cfg->npcpu > 0 ? cfg->pcpu[0] : -1; break;
    default:                return PLAT_CHA_TID_OFF;
    }
    if (cpu < 0) return PLAT_CHA_TID_OFF;
    int core = plat_cpu_core_id(cpu);
    if (core < 0) return PLAT_CHA_TID_OFF;
    if (cpu_out) *cpu_out = cpu;
    return (int)CHA_FILTER0_TID(core, 0);
}

/* The four slots of a pass-1 group, by MEANING rather than by index -- the
 * three flavours order them differently and reading slot 1 as "inserts" would
 * be right for two of them and silently wrong for the third.
 *
 *   IRQ / PRQ:  0 TOR_OCCUPANCY  1 TOR_INSERTS  2 RxC_INSERTS  3 RxC_*_REJ
 *   RRQ:        0 RxC_OCCUPANCY  1 RxC_INSERTS  2 RRQ1_REJECT  3 TOR_INSERTS
 */
typedef struct { int occ, tor_ins, q_ins, rej; } sfb_p1_slots_t;

static sfb_p1_slots_t sfb_p1_slots(int group)
{
    sfb_p1_slots_t s = { 0, 1, 2, 3 };
    if (group == BW_PMON_SFB_INGRESS_RRQ) { s.tor_ins = 3; s.q_ins = 1; s.rej = 2; }
    return s;
}

/* Program @group on every CHA of both sockets, EVERY CELL, even when that
 * group is already programmed.
 *
 * THE REPROGRAM IS THE RESET, and that is why it must not be skipped.  These
 * cells read ONE snapshot at the end of the window instead of differencing a
 * pair, which is what makes the shutter interval exactly the measured region
 * -- but it only works if the counters START AT ZERO, and plat_cha_program()
 * is the only thing that zeroes them.
 *
 * MEASURED, 2026-08-22 (log/ldir_sf_busy/smoke_20260822_2254): with an
 * `if (e->cha_prog == group) return 0;` memo here, four identical rung-0
 * cells reported 30.0M, 60.1M, 90.2M and 120.2M inserts on CHA X -- each cell
 * carrying every earlier cell's window as well as its own.  It is the worst
 * shape a counter bug can take: every ratio stays plausible, and the plan
 * puts `same` and `diff` next to each other in the SAME pass, so the second
 * of the pair inflates and the first does not.  That difference is the
 * experiment's primary signal, so the memo would have manufactured the
 * result.
 *
 * The cost it was avoiding is ~600 MSR writes, a few milliseconds, outside
 * the measured window of a 6-second cell. */
static int sfb_program(env_t *e, const cfg_t *cfg, int group)
{
    if (!e->chah || group < 0) return -1;
    const plat_cha_evt_t *ev = (const plat_cha_evt_t *)BW_PMON_GROUPS[group];
    /* THE TID IS PART OF THE PROGRAMMING, not a separate step.  FILTER0 is
     * sticky package state, so plat_cha_program_tid() writes it on EVERY call
     * -- the tid on a pass that wants one, ZERO on every other pass.  Without
     * that a tid'd pass would leave its filter behind and the NEXT pass would
     * report one core's counts under a class-average column name, with no
     * error anywhere (ds §9 rule 1). */
    int cpu = -1;
    const int tid = sfb_pass_tid(cfg, group, &cpu);
    if (plat_cha_program_tid(e->chah, ev, PLAT_CHA_SLOTS, tid) < 0) {
        e->cha_prog = -1;
        return -1;
    }
    e->cha_prog     = group;
    e->cha_tid      = tid;
    e->cha_tid_cpu  = cpu;
    return 0;
}

/* ---- the v2.3 census's report.txt summary (ds 2026-08-25 update §7) ------
 *
 * `raw/pmon_passes.csv` is the data; this is the thing a person reads without
 * a script. One block per pass, one line per (rung, cha_rel, slot), carrying
 * the MEDIAN over reps of CHA X and CHA Y -- median rather than mean for the
 * same reason every latency figure here is a median (a single contaminated rep
 * moves a mean and not a median), and X beside Y because "did the control
 * slice move too" is the first question asked of every one of these counters.
 *
 * Bounded by construction: at most HI_SFB_SUMM_REPS reps are kept per bucket
 * and the rest are dropped with a note, rather than growing without limit in a
 * run whose --reps someone set to 64. */
#define HI_SFB_SUMM_REPS 16
typedef struct {
    double x[HI_SFB_SUMM_REPS];
    double y[HI_SFB_SUMM_REPS];
    int    n;        /* kept */
    int    seen;     /* offered -- differs from n when the cap bit */
} sfb_summ_t;

/* [pass][rung][rel][slot]. Pass 0 is unused so the index is the pass number. */
struct sfb_summary {
    sfb_summ_t c[HI_SFB_MAX_PASSES + 1][HI_MAX_TARGETS][HI_SFB_NREL]
                [PLAT_CHA_SLOTS];
};

static void sfb_summ_add(sfb_summary_t *sm, int pass, int rung_i, int rel,
                         int slot, double x, double y)
{
    if (!sm || pass < 1 || pass > HI_SFB_MAX_PASSES) return;
    if (rung_i < 0 || rung_i >= HI_MAX_TARGETS) return;
    if (rel < 0 || rel >= HI_SFB_NREL) return;
    if (slot < 0 || slot >= PLAT_CHA_SLOTS) return;
    sfb_summ_t *b = &sm->c[pass][rung_i][rel][slot];
    b->seen++;
    if (b->n >= HI_SFB_SUMM_REPS) return;
    b->x[b->n] = x;
    b->y[b->n] = y;
    b->n++;
}

/* ---- the v2.3 census's counter sink (ds 2026-08-25 update §7) ------------
 *
 * `raw/pmon_passes.csv`, LONG FORMAT: one row per (cell, CHA, slot).
 *
 * WHY NOT MORE COLUMNS IN result.csv.  schema 5 is frozen, and it is frozen
 * for a reason that is about evidence rather than tidiness: the v2.3 campaign
 * re-runs passes 1-5, and "the old columns reproduce byte for byte" is gate U9
 * -- the thing that says the machine was the same machine.  Adding columns
 * would change every row of every file the comparison is against.
 *
 * WHY LONG AND NOT WIDE.  A census pass has thirty-two CHAs x four slots of
 * readings per cell and the wide form of that is a 128-column table that is
 * mostly empty for every non-census pass.  Long format also lets the extractor
 * key on the EVENT rather than on the slot number, which matters for the Q-D
 * passes: three of them put a different opcode in slot 0, and a reader who
 * keyed on "slot 0" would silently merge RdCur with RdData.
 *
 * WHAT `cha_role` MEANS.  X is the snoop filter under test, Y the control
 * slice, Xreq the requester-side box of a cross-socket row, and `other` is
 * every remaining CHA -- written only by the census passes, because for every
 * other pass the other boxes are noise the run has no use for. */
static void sfb_write_pass_rows(env_t *e, const cfg_t *cfg,
                                const hi_sfb_cell_t *c,
                                const plat_cha_delta_t *d, int group,
                                double window_s)
{
    if (!e || !e->ctx || !d || group < 0) return;
    FILE *pf = plat_report_raw(e->ctx->rep, "pmon_passes.csv");
    if (!pf) return;
    if (!e->pass_csv_hdr) {
        fprintf(pf, "cell,rep,rung,cha_rel,pmon_pass,group,sock,cha,slot,"
                    "event,umask,xtra,tid,value,window_s,cha_role\n");
        e->pass_csv_hdr = 1;
    }

    const int census = bw_pmon_sfb_is_census((bw_pmon_group_t)group);
    const int xsock  = (cfg->home_sock != cfg->req_sock);
    const cha_mon_evt_t *ev = BW_PMON_GROUPS[group];
    char rung[32];
    target_str(rung, sizeof rung, c->rung_gib_s);

    for (int sock = 0; sock < PLAT_CHA_SOCKETS; sock++) {
        int ids[PLAT_CHA_MAX];
        const int n = plat_cha_active_list(e->chah, sock, ids,
                                           (int)(sizeof ids / sizeof ids[0]));
        for (int i = 0; i < n; i++) {
            const int cha = ids[i];
            const char *role = NULL;
            if (sock == cfg->home_sock && cha == cfg->cha_x)      role = "X";
            else if (sock == cfg->home_sock && cha == cfg->cha_y) role = "Y";
            else if (xsock && sock == cfg->req_sock && cha == cfg->cha_x)
                role = "Xreq";
            else if (census)                                      role = "other";
            if (!role) continue;
            for (int slot = 0; slot < PLAT_CHA_SLOTS; slot++) {
                if (!ev[slot].name || !ev[slot].name[0]) continue;
                /* The xtra column carries the FULL extended-umask value as it
                 * was programmed, not the slot index, because that is what
                 * tells two opcode-filtered readings of the same event apart
                 * (ds §7). */
                fprintf(pf,
                        "%d,%d,%s,%s,%d,%s,%d,%d,%d,0x%02x,0x%02x,0x%llx,%d,"
                        "%lld,%.6f,%s\n",
                        c->cell_seq, c->rep, rung, HI_SFB_REL_NAMES[c->rel],
                        c->pmon_pass, BW_PMON_GROUP_NAMES[group], sock, cha,
                        slot, ev[slot].event, ev[slot].umask,
                        (unsigned long long)ev[slot].umask_ext,
                        e->cha_tid,
                        (long long)plat_cha_at(d, sock, cha, slot),
                        window_s, role);
            }
        }
    }
    fflush(pf);
}

/* Print the per-pass X/Y table at the end of report.txt (ds §7).
 *
 * ONE BLOCK PER PASS, and it names the EVENT beside every slot: the four slots
 * mean different things in every group, three of the Q-D groups put a
 * different opcode in slot 0, and a reader who had to hold the group tables in
 * their head would misread the table more often than not. */
static void sfb_print_pass_summary(exp_ctx_t *ctx, const cfg_t *cfg,
                                   const sfb_summary_t *sm)
{
    if (!ctx || !sm) return;
    plat_report_say(ctx->rep,
        "\n=== v2.3 queue census: per-pass CHA X / CHA Y summary "
        "(median over reps) ===\n");
    plat_report_say(ctx->rep,
        "CHA X = %d (the snoop filter under test, socket %d); CHA Y = %d (the "
        "control slice).  Values are RAW counts over the cell's window, not "
        "rates -- raw/pmon_passes.csv carries the window length per row.\n",
        cfg->cha_x, cfg->home_sock, cfg->cha_y);
    for (int i = 0; i < cfg->npasses; i++) {
        const int pass  = cfg->passes[i];
        const int group = sfb_pass_group(cfg, pass);
        if (group < 0 || pass < 1 || pass > HI_SFB_MAX_PASSES) continue;
        /* A pass listed twice prints once. */
        int dup = 0;
        for (int j = 0; j < i; j++) if (cfg->passes[j] == pass) dup = 1;
        if (dup) continue;
        plat_report_say(ctx->rep, "\n-- pass %d (%s)%s%s\n", pass,
                        BW_PMON_GROUP_NAMES[group],
                        bw_pmon_sfb_is_census((bw_pmon_group_t)group)
                            ? "  [census: raw/pmon_passes.csv has all 32 CHAs]" : "",
                        bw_pmon_sfb_is_undoc((bw_pmon_group_t)group)
                            ? "  [UNDOCUMENTED encodings -- A/B, not a result]" : "");
        for (int slot = 0; slot < PLAT_CHA_SLOTS; slot++) {
            const cha_mon_evt_t *ev = &BW_PMON_GROUPS[group][slot];
            if (!ev->name || !ev->name[0]) continue;
            int any = 0;
            for (int r = 0; r < cfg->nvtgt && !any; r++)
                for (int rel = 0; rel < HI_SFB_NREL && !any; rel++)
                    if (sm->c[pass][r][rel][slot].n) any = 1;
            if (!any) continue;
            plat_report_say(ctx->rep, "   slot %d  %-32s\n", slot, ev->name);
            for (int r = 0; r < cfg->nvtgt; r++)
                for (int rel = 0; rel < HI_SFB_NREL; rel++) {
                    const sfb_summ_t *b = &sm->c[pass][r][rel][slot];
                    if (!b->n) continue;
                    plat_dist_t dx, dy;
                    plat_dist_dbl(b->x, (size_t)b->n, &dx);
                    plat_dist_dbl(b->y, (size_t)b->n, &dy);
                    char rg[32];
                    target_str(rg, sizeof rg, cfg->vtgt[r]);
                    plat_report_say(ctx->rep,
                        "      %-13s %-8s  X %18.0f   Y %18.0f   (n=%d%s)\n",
                        rg, HI_SFB_REL_NAMES[rel], dx.p50, dy.p50, b->n,
                        b->seen > b->n ? ", capped" : "");
                }
        }
    }
    plat_report_say(ctx->rep, "\n");
}

/* ---- the lists (ds §3.1) ------------------------------------------------ */

/* Copy a bw_alloc chunk list into hi_lists' neutral form.  Returns the count,
 * or -1 when it would not fit @max. */
static int sfb_chunks_of(const bw_buf_t *b, hi_list_chunk_t *out, int max)
{
    if (!b || b->nchunks > max) return -1;
    for (int i = 0; i < b->nchunks; i++) {
        out[i].virt  = b->chunks[i].virt;
        out[i].phys  = b->chunks[i].phys;
        out[i].bytes = b->chunks[i].bytes;
    }
    return b->nchunks;
}

/* G7 (ds §3.1 step 3): re-hammer a sample of @lines on the real machine and
 * return the fraction that measured @cha.
 *
 * THE MAP IS AN ENUMERATION TOOL, NOT A CONCLUSION.  Everything downstream
 * reads as "N requests per second on ONE snoop filter"; if the table were
 * stale -- a different boot, a different SNC mode, a hugepage outside the
 * windows the high table was fitted over -- the lines would be spread over
 * several slices and the flat probe curve that resulted would be the most
 * convincing possible version of the wrong answer.  So every list is checked
 * against the hardware before it is used, and this is also the map's own
 * live re-verification once per run.
 *
 * Returns the purity in [0,1], or -1.0 when the hammer could not run. */
static double sfb_purity(env_t *e, const cfg_t *cfg, volatile uint64_t **lines,
                         long n, int cha, FILE *lf, const char *tag)
{
    if (!e->chah || n <= 0) return -1.0;
    /* ONE event, TOR_INSERTS.IA, in slot 0: cha_sieve_hammer() takes the
     * argmax of that slot over every CHA of the socket.  The sweep's own
     * group is programmed afterwards. */
    static const plat_cha_evt_t HAM[1] = {
        { "TOR_INSERTS.IA", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
          (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
    };
    if (plat_cha_program(e->chah, HAM, 1) < 0) return -1.0;
    e->cha_prog    = -1;
    e->cha_tid     = PLAT_CHA_TID_OFF;   /* plat_cha_program() cleared FILTER0 */
    e->cha_tid_cpu = -1;

    long idx[4096];
    long ns = hi_lists_sample_idx(n, 256, cfg->seed ^ (uint64_t)cha, idx,
                                  (long)(sizeof idx / sizeof idx[0]));
    if (ns <= 0) return -1.0;

    long ok = 0, wrong = 0, undecided = 0;
    for (long i = 0; i < ns; i++) {
        uint64_t best = 0, second = 0;
        int c = cha_sieve_hammer(e->chah, cfg->home_sock, 0, cfg->hammer_cpu,
                                 lines[idx[i]], HI_SFB_HAMMER_K, &best,
                                 &second);
        if (c < 0)        { undecided++; continue; }
        if (c == cha)       ok++;
        else                wrong++;
    }
    /* PURITY IS OVER THE LINES THE INSTRUMENT COULD ANSWER FOR, and the
     * distinction is not pedantic.  Two different things can go wrong:
     *
     *   a line hammers to ANOTHER CHA  -> the enumeration is wrong, the list
     *                                     is aimed at the wrong slice, and
     *                                     everything downstream is void;
     *   the hammer cannot localize it  -> the INSTRUMENT was noisy on that
     *                                     sample (its argmax needs a clear
     *                                     winner), which says nothing at all
     *                                     about the line.
     *
     * Counting the second against purity let ambient noise fail a list that
     * was perfect: the 2026-08-22 calibration measured 253 matched, 0 wrong
     * and 3 unlocalized out of 256 and reported "purity 0.9883", below the
     * gate, for a list where every line the hammer could read was correct.
     *
     * So the unlocalized sample is reported and gated SEPARATELY: a few is
     * ordinary, many means the box is noisy or a prefetcher is on, and that
     * is a different problem with a different fix. */
    long decided = ok + wrong;
    double purity = decided > 0 ? (double)ok / (double)decided : -1.0;
    double undec  = (double)undecided / (double)ns;
    if (lf)
        fprintf(lf, "G7 %s: purity %.4f over %ld localized lines (%ld matched, "
                "%ld on ANOTHER CHA) against CHA %d; %ld of %ld sampled lines "
                "could not be localized (%.1f%%)\n",
                tag, purity, decided, ok, wrong, cha, undecided, ns,
                100.0 * undec);
    if (undec > HI_SFB_UNDECIDED_MAX)
        fprintf(stderr, "[warn] the CHA hammer could not localize %.1f%% of "
                "the %s sample (%ld of %ld).  That is the INSTRUMENT, not the "
                "list: its argmax needs a clear winner, so a busy box or a "
                "live prefetcher on cpu %d produces this.  The purity above is "
                "computed over the lines it COULD read.\n",
                100.0 * undec, tag, undecided, ns, cfg->hammer_cpu);
    if (decided == 0) {
        fprintf(stderr, "[warn] the CHA hammer localized NONE of the %ld %s "
                "samples -- purity is unknown, not 1.0\n", ns, tag);
        return -1.0;
    }
    return purity;
}

/* Which CHA has the most lines in the scan pool, ignoring @not_this?
 *
 * WHY THE MOST, AND WHY NOT A HAMMER.  `auto` only has to pick SOME slice --
 * every slice is as good a snoop filter as any other, and the run records
 * which one it used because different slices sit at different mesh distances
 * from the probe (ds §10 item 10: absolute latencies are comparable inside a
 * run, not across runs).  What `auto` must NOT do is pick a slice the pool
 * cannot fill: the ring and the arena together need thousands of lines, and a
 * slice that the allocator happened to under-serve would make the run refuse
 * later with a confusing message.  So it picks by YIELD, and the hammer's job
 * (G7, in sfb_purity) stays what it is -- verifying the choice against the
 * machine rather than making it. */
static int sfb_pick_cha(const plat_addr_map_t *m, const hi_list_chunk_t *ch,
                        int nch, int half, int not_this, long *yield_out)
{
    /* ONE PASS OVER THE POOL, not one per slice.  The obvious loop -- call
     * hi_lists_enum() for each of the 64 possible CHAs -- re-reads 8.4 million
     * lines 64 times and turns a calibration into a two-minute stall that
     * looks like a hang.  The predicate is per line, so the histogram costs
     * one pass. */
    long counts[PLAT_CHA_MAX];
    memset(counts, 0, sizeof counts);

    hi_list_filter_t f;
    if (hi_lists_filter_half(m, half, 0, &f) != 0) return -1;  /* mask + val */

    for (int c = 0; c < nch; c++) {
        for (uint64_t off = 0; off + 64 <= ch[c].bytes; off += 64) {
            uint64_t pa = ch[c].phys + off;
            int cha = plat_addr_cha_of(m, pa);
            if (cha < 0 || cha >= PLAT_CHA_MAX) continue;
            uint32_t set = plat_addr_set_of(m, pa);
            if (set == 0xFFFFFFFFu) continue;
            if ((set & f.set_mask) != f.set_val) continue;
            counts[cha]++;
        }
    }

    long best_n = -1;
    int  best   = -1;
    for (int cha = 0; cha < PLAT_CHA_MAX; cha++) {
        if (cha == not_this) continue;
        if (counts[cha] > best_n) { best_n = counts[cha]; best = cha; }
    }
    if (yield_out) *yield_out = best_n;
    return best_n > 0 ? best : -1;
}

/* The arena the pair pool is FIRST aimed at.  Every cell re-aims it
 * (hi_pair_set_arena), so this only has to be a list of the right length --
 * the first cha_rel of the plan is the natural choice and makes rung 0 of
 * cell 0 need no switch at all. */
/* Order two line VAs.  Used to make the device family searchable so the
 * mixture's host arena can exclude it (see sfb_build_lists). */
static int cmp_vaddr(const void *a, const void *b)
{
    volatile uint64_t *x = *(volatile uint64_t *const *)a;
    volatile uint64_t *y = *(volatile uint64_t *const *)b;
    return x < y ? -1 : (x > y ? 1 : 0);
}

static volatile uint64_t *const *env_sfb_first_arena(const env_t *e,
                                                     const cfg_t *cfg)
{
    return e->arena[cfg->rels[0]];
}

/* The PA behind one line of an enumerated list.  The chunk table is the only
 * pure translation between the VAs a list carries and the PAs the set index is
 * a function of; hi_lists_set_hist_chunks() does the same walk for its own
 * histogram.  Returns 0 -- never a legal line PA here -- when @va lies in no
 * chunk, which means the caller mixed two buffers' lists. */
static uint64_t sfb_pa_of(const hi_list_chunk_t *ch, int nch, const void *va)
{
    const char *v = (const char *)va;
    for (int i = 0; i < nch; i++) {
        const char *b = (const char *)ch[i].virt;
        if (v >= b && (uint64_t)(v - b) < ch[i].bytes)
            return ch[i].phys + (uint64_t)(v - b);
    }
    return 0;
}

/* ---- v2.1's PIN LIST (ds §14.3) ----------------------------------------- *
 *
 * P host lines in EVERY set the device family occupies, cut from the same band
 * filter and the same scan pool, with the family's own lines EXCLUDED.
 *
 * WHY THE HOST HAS TO SUPPLY WAYS AT ALL.  v2's `alloc.dev(victim)` packed 64
 * device lines into one set and expected the snoop filter to victimise on
 * every insert.  It does not: the DCOH holds at most N* in [4, 8) lines of one
 * host SF set (doc/opened_issues/dcoh_set_assoc/README.md), so the device runs
 * out of its OWN capacity long before the set's 25 ways fill, and what the run
 * measured was the DCOH releasing its own lines -- ins/op 1.99, not 1.  v2.1
 * turns that around: the device keeps a family it demonstrably HOLDS (N_dev =
 * 4 per set, every re-read a DCOH hit that the host never sees) and the HOST
 * pins the other P ways.  P + N_dev >= 26 then leaves no free way, and the
 * entry the filter takes is the oldest -- which is the device's, because a
 * DCOH hit never reaches the host to refresh it.
 *
 * THE ORDER OF THE LIST IS PART OF THE CONSTRUCTION, and this is the trap that
 * would be invisible in the numbers.  The pair pool cuts the list into
 * 2 x npairs CONTIGUOUS slices, one buffer per core.  Set-major order would
 * put all P = 22 lines of a set into one slice, i.e. into one core's L2 -- and
 * lines of ONE snoop-filter set share PA[16:6], so they also share PA[11:6]
 * and PA[15:6]: they are one L1 set and one 16-way L2 set.  22 lines would
 * thrash out of the private cache, the entries would leave the snoop filter
 * for the LLC, and the pool would pin nothing while reporting its commanded
 * rate.  ROUND-ROBIN over the sets instead: each core then holds
 * P x K / (2 x npairs) / K lines of any one set -- 1.4 on the sfb rows, far
 * under the 12 of ds §12's per-core budget.
 *
 * Returns 0, or -1 with a message on stderr (the run must not start). */
static int sfb_build_pin(env_t *e, cfg_t *cfg, hi_sfb_rel_t rel,
                         const hi_list_chunk_t *chunks, int nch,
                         const hi_list_filter_t *f,
                         volatile uint64_t **buf, long cap, FILE *lf)
{
    const int P = cfg->pin_ways;
    const int K = cfg->arena_band_k;
    uint32_t  nsets = plat_addr_nsets(&cfg->amap);
    int       rcv = -1;

    if (nsets == 0 || nsets > HI_SFB_MAX_SETS) {
        fprintf(stderr, "REFUSED: the map's set range is unverified, so the "
                "pin list cannot be bucketed by set (ds §14.3)\n");
        return -1;
    }

    /* WHICH SETS THE FAMILY IS IN.  The pin lines must land in exactly those,
     * because the arithmetic P + N_dev is per set: P ways in a set the device
     * never touches evict nothing, and a family set with no pin lines never
     * overflows.  plat_walk_set_hist() indexes by ABSOLUTE set number, which
     * is also how the pin histogram below is indexed, so the two are directly
     * comparable. */
    uint32_t *fhist = calloc(nsets, sizeof *fhist);
    uint32_t *phist = calloc(nsets, sizeof *phist);
    volatile uint64_t **by_set = calloc((size_t)nsets * (size_t)P,
                                        sizeof *by_set);
    if (!fhist || !phist || !by_set) {
        fprintf(stderr, "REFUSED: out of memory (pin list)\n");
        goto done;
    }
    if (plat_walk_set_hist(&e->dev->map, &e->dev_arena[rel],
                           (uint32_t)e->arena_n[rel], fhist) < 0) {
        fprintf(stderr, "REFUSED: the device family's per-set histogram could "
                "not be computed, so the pin list has no sets to aim at\n");
        goto done;
    }

    long m = hi_lists_enum(&cfg->amap, chunks, nch, f, buf, cap, NULL);
    if (m < 0) {
        fprintf(stderr, "REFUSED: pin list enumeration failed\n");
        goto done;
    }

    /* TWO DIFFERENT NUMBERS, and conflating them is how a working construction
     * reads as a broken one.
     *   @skipped_family  candidates REJECTED for being family lines.  It is a
     *                    diagnostic and it is EXPECTED TO EQUAL THE WHOLE
     *                    FAMILY: both lists come out of the same window
     *                    through the same band filter, so every family line
     *                    turns up in the enumeration and every one of them
     *                    must be thrown away.  A LOW number here is the
     *                    suspicious one -- it would mean the two lists are not
     *                    really in the same sets.
     *   @overlap         family lines that survived INTO the emitted pin list.
     *                    That is ds §14.9's `pin_overlap_dev_family`, and it
     *                    is the one that must be 0: a pin line the device also
     *                    holds is a host/device ping-pong counted as a pin. */
    long skipped_family = 0, overlap = 0, taken = 0;
    for (long i = 0; i < m && i < cap; i++) {
        uint64_t pa = sfb_pa_of(chunks, nch, (const void *)buf[i]);
        if (!pa) continue;
        uint32_t set = plat_addr_set_of(&cfg->amap, pa);
        if (set == 0xFFFFFFFFu || set >= nsets) continue;
        if (fhist[set] == 0u)     continue;    /* not a family set */
        if (phist[set] >= (uint32_t)P) continue;
        /* THE FAMILY'S OWN LINES ARE NOT PIN LINES.  Both come out of the same
         * scan pool through the same band filter, so without this the pool
         * would RFO lines the device is holding -- and every such line would
         * be a host/device ping-pong counted as a pin.  The family is 2^k0
         * entries, and this runs only for a line that would otherwise be
         * taken, so the linear scan costs ~P x K x 2^k0 compares once. */
        int is_family = 0;
        for (long j = 0; j < e->arena_n[rel]; j++)
            if (e->arena[rel][j] == buf[i]) { is_family = 1; break; }
        if (is_family) { skipped_family++; continue; }
        by_set[(size_t)set * (size_t)P + phist[set]] = buf[i];
        phist[set]++;
        taken++;
    }

    long hmin = -1, hmax = -1, nsets_hit = 0;
    for (uint32_t i = 0; i < nsets; i++) {
        if (!phist[i]) continue;
        nsets_hit++;
        if (hmin < 0 || (long)phist[i] < hmin) hmin = (long)phist[i];
        if ((long)phist[i] > hmax) hmax = (long)phist[i];
    }
    e->pin_hist_min = hmin;
    e->pin_hist_max = hmax;
    e->pin_sets     = nsets_hit;

    /* G-P (ds §14.6).  REFUSES rather than degrades, for the same reason G14's
     * first half does: a set one pin line short is a set that never overflows,
     * and its device entries then live forever -- a `pinfit` set hiding inside
     * a `victim` line, with nothing downstream able to tell. */
    if (!hi_sfb_gate_pin_hist(phist, (int)nsets, K, P)) {
        fprintf(stderr, "REFUSED: G-P (ds §14.6): the %s pin list holds "
                "%ld..%ld lines in each of %ld sets, and the construction "
                "needs EXACTLY %d in each of %d.  A short set is one where "
                "P + N_dev stays under the %d ways, so the snoop filter never "
                "victimises there and the device's entries live forever -- a "
                "`pinfit` set wearing a `victim` label.  Grow --sfb-bytes so "
                "the scan pool yields more lines per set.\n",
                HI_SFB_REL_NAMES[rel], hmin, hmax, nsets_hit, P, K,
                HI_SFB_WAYS);
        goto done;
    }

    /* ROUND-ROBIN EMIT (see the header comment): way 0 of every set, then way
     * 1 of every set, ... so any contiguous slice of the list spreads over all
     * K sets instead of filling one. */
    e->pin[rel] = calloc((size_t)taken, sizeof *e->pin[0]);
    if (!e->pin[rel]) {
        fprintf(stderr, "REFUSED: out of memory (pin list)\n");
        goto done;
    }
    long n = 0;
    for (int w = 0; w < P; w++)
        for (uint32_t set = 0; set < nsets; set++)
            if (phist[set] > (uint32_t)w)
                e->pin[rel][n++] = by_set[(size_t)set * (size_t)P + w];
    e->pin_n[rel] = n;

    /* THE LEAK CHECK, on the list that will actually be walked.  The skip
     * above is the mechanism; this is the evidence that the mechanism held,
     * and they are checked separately because a bug in the skip would make
     * the skip's own counter agree with itself. */
    for (long i = 0; i < n; i++)
        for (long j = 0; j < e->arena_n[rel]; j++)
            if (e->arena[rel][j] == e->pin[rel][i]) { overlap++; break; }
    e->pin_overlap = overlap;
    if (overlap) {
        fprintf(stderr, "REFUSED: %ld of the %s pin list's %ld lines are ALSO "
                "device family lines (ds §14.9: pin_overlap_dev_family must be "
                "0).  The pin pool would RFO lines port 0 is holding, and every "
                "one of them would be a host/device ping-pong counted as a "
                "pin.\n", overlap, HI_SFB_REL_NAMES[rel], n);
        goto done;
    }

    if (lf)
        fprintf(lf, "pin list[%s]: %ld lines, %d per set over %ld sets "
                "(K = %d), %ld family lines skipped (the whole family is %ld), "
                "0 family lines in the list, round-robin over the sets\n",
                HI_SFB_REL_NAMES[rel], n, P, nsets_hit, K, skipped_family,
                e->arena_n[rel]);
    e->pin_skipped_family = skipped_family;
    rcv = 0;
done:
    free(fhist); free(phist); free(by_set);
    return rcv;
}

/* Build every list this invocation needs, verify them, and report.
 * Returns 0, or -1 with a message (the run must not start).
 *
 * WHICH LISTS EXIST DEPENDS ON --cha-rel, and the reason `same_set` cannot
 * share an invocation with the other two is here: `diff` and `same` put the
 * PROBE in set-half 0 and differ only in where the PRESSURE goes, so they
 * share one ring; `same_set` puts the probe and the pressure in the SAME
 * band of sets, which is a different ring of a different set of lines.  Two
 * rings in one process would mean two chains, two holder pools and two
 * rung-0 baselines -- i.e. two experiments. */
static int sfb_build_lists(env_t *e, cfg_t *cfg, FILE *lf)
{
    hi_list_chunk_t chunks[4096];
    int nch = sfb_chunks_of(e->sfb_pool, chunks,
                            (int)(sizeof chunks / sizeof chunks[0]));
    if (nch < 0) {
        fprintf(stderr, "REFUSED: the scan pool has more chunks than the "
                "list builder can take\n");
        return -1;
    }
    double t0 = now_s();
    long cap = (long)(e->sfb_pool->bytes / HI_LINE);

    int same_set = (cfg->nrels == 1 && cfg->rels[0] == HI_SFB_REL_SAME_SET);
    hi_list_filter_t f_ring, f_same, f_diff;

    if (same_set) {
        if (hi_lists_filter_band(&cfg->amap, (uint32_t)cfg->same_set_k,
                                 (uint32_t)cfg->same_set_band, cfg->cha_x,
                                 &f_ring) != 0) {
            fprintf(stderr, "REFUSED: --same-set-k %d band %d is not a band of "
                    "this map's set field\n", cfg->same_set_k,
                    cfg->same_set_band);
            return -1;
        }
        f_same = f_ring;                       /* one band, two slices of it */
    } else {
        /* The probe's half is always the WHOLE half: its ring has to spread
         * over the sets so the holder's copies never fill one. */
        if (hi_lists_filter_half(&cfg->amap, HI_LISTS_SET_HALF_PROBE,
                                 cfg->cha_x, &f_ring) != 0) {
            fprintf(stderr, "REFUSED: cannot build a set-half filter (the "
                    "map's set range is unverified?)\n");
            return -1;
        }
        /* The PRESSURE's half is a band of K sets inside it when the cell asks
         * for one (ds §3.1): `alloc.dev(victim)` needs 64 lines per set to get
         * over the 25 ways, and a 2048-line arena spread over the whole half's
         * 1024 sets would be 2 -- an arena that never victimises, wearing a
         * `victim` label.  K = 0 is the whole half, which is every other
         * cell. */
        int filt_ok;
        if (cfg->arena_band_k)
            /* --arena-band-bits constrains WHICH set-index bits the band may
             * vary over; 0 reproduces the adjacent band exactly.  It exists
             * because a host SF set and a DCOH bucket are not the same object
             * (device_cached_not_tracked section 12). */
            filt_ok = hi_lists_filter_band_half_bits(&cfg->amap,
                          (uint32_t)cfg->arena_band_k,
                          (uint32_t)cfg->same_set_band, HI_LISTS_SET_HALF_PRESS,
                          (uint32_t)cfg->arena_band_bits,
                          cfg->cha_x, &f_same) == 0
                   && hi_lists_filter_band_half_bits(&cfg->amap,
                          (uint32_t)cfg->arena_band_k,
                          (uint32_t)cfg->same_set_band, HI_LISTS_SET_HALF_PRESS,
                          (uint32_t)cfg->arena_band_bits,
                          cfg->cha_y, &f_diff) == 0;
        else
            filt_ok = hi_lists_filter_half(&cfg->amap, HI_LISTS_SET_HALF_PRESS,
                                           cfg->cha_x, &f_same) == 0
                   && hi_lists_filter_half(&cfg->amap, HI_LISTS_SET_HALF_PRESS,
                                           cfg->cha_y, &f_diff) == 0;
        if (!filt_ok) {
            fprintf(stderr, "REFUSED: cannot build the pressure's filter "
                    "(band K = %d, band %d, set-half %d) -- K must be a power "
                    "of two that fits inside one half of this map's %u sets\n",
                    cfg->arena_band_k, cfg->same_set_band,
                    HI_LISTS_SET_HALF_PRESS, plat_addr_nsets(&cfg->amap));
            return -1;
        }
    }

    volatile uint64_t **buf = calloc((size_t)cap, sizeof *buf);
    if (!buf) { fprintf(stderr, "REFUSED: out of memory (list buffer)\n"); return -1; }

    long skipped = 0;
    long n = hi_lists_enum(&cfg->amap, chunks, nch, &f_ring, buf, cap, &skipped);
    if (n < 0) { free(buf); fprintf(stderr, "REFUSED: enumeration failed\n"); return -1; }
    if (lf)
        fprintf(lf, "list ring: %ld lines on CHA %d (mask 0x%x val 0x%x), "
                "%ld lines the map refused\n", n, f_ring.cha, f_ring.set_mask,
                f_ring.set_val, skipped);
    /* THE MAP REFUSING LINES IS NOT A ROUNDING ERROR.  Every refusal is a
     * hugepage outside the windows the high table was fitted over, and a run
     * whose pool is mostly refused has aimed a fraction of the traffic it
     * thinks it has. */
    if (skipped > cap / 2) {
        free(buf);
        fprintf(stderr, "REFUSED: the map could not answer for %ld of %ld "
                "lines -- it was fitted over different memory than this run "
                "allocated (ds §3.1 step 1)\n", skipped, cap);
        return -1;
    }

    long want_ring  = cfg->ring_lines;
    /* Resolved at PARSE level from (generator, release, --arena-lines): ds
     * §3.1's yield table, and for the device it is the difference between the
     * two `alloc` cells rather than a detail.  It used to be overridden to
     * 8192 here, which is why v1 had only the `cleanevict` shape. */
    long want_arena = cfg->arena_lines_want;
    if (cfg->sfb_dev) {
        /* THE DEVICE RING IS A WALKER FAMILY, not an enumerated table: the
         * 2^k lines of (CHA X, set-half 0) inside the window, in the order
         * the walker will visit them.  Its VAs go into e->sfb_ring so the
         * holder pool, G7 and the per-cell flush treat it exactly like a
         * host ring.  Arenas below are still enumerated from the window. */
        int k = 0;
        while ((1L << k) < want_ring) k++;
        if ((1L << k) != want_ring) {
            free(buf);
            fprintf(stderr, "REFUSED: --ring-lines %ld is not a power of two; "
                    "a walker ring is exactly 2^k lines\n", want_ring);
            return -1;
        }
        if (hi_dev_family(e->dev, 1, cfg->cha_x, f_ring.set_mask, f_ring.set_val,
                          k, lf) != 0) {
            free(buf);
            return -1;
        }
        e->sfb_ring = calloc((size_t)want_ring, sizeof *e->sfb_ring);
        if (!e->sfb_ring) { free(buf); return -1; }
        if (hi_dev_ring_list(e->dev, e->sfb_ring, want_ring) != want_ring) {
            free(buf); return -1;
        }
        e->ring_n = want_ring;
        {
            uint32_t hist[4096]; uint32_t nsets = plat_addr_nsets(&cfg->amap);
            long mx = nsets <= 4096
                    ? plat_walk_set_hist(&e->dev->map, &e->dev->w1, (uint32_t)want_ring, hist)
                    : -1;
            if (lf) fprintf(lf, "walker ring: 2^%d lines on CHA %d (mask 0x%x val 0x%x), "
                            "m_full %d, base 0x%llx, per-set max %ld\n", k, cfg->cha_x,
                            f_ring.set_mask, f_ring.set_val, e->dev->m1_full,
                            (unsigned long long)e->dev->w1.base, mx);
        }
        FILE *wf = plat_report_raw(e->ctx->rep, "walk_ring_p1.txt");
        if (wf) { plat_walk_print(&e->dev->w1, wf); fflush(wf); }
    } else if (n < want_ring + (same_set ? want_arena : 0)) {
        free(buf);
        fprintf(stderr, "REFUSED: the scan pool yields %ld lines for CHA %d "
                "but the ring%s needs %ld -- grow --sfb-bytes\n", n, f_ring.cha,
                same_set ? " and the arena" : "", 
                want_ring + (same_set ? want_arena : 0));
        return -1;
    }

    if (!cfg->sfb_dev) {
        e->sfb_ring = calloc((size_t)want_ring, sizeof *e->sfb_ring);
        if (!e->sfb_ring) { free(buf); return -1; }
        memcpy(e->sfb_ring, buf, (size_t)want_ring * sizeof *e->sfb_ring);
        e->ring_n = want_ring;
    }

    if (same_set) {
        /* The arena is the NEXT slice of the same band, so the two never
         * share a line while sharing every set. */
        e->arena[HI_SFB_REL_SAME_SET] =
            calloc((size_t)want_arena, sizeof *e->arena[0]);
        if (!e->arena[HI_SFB_REL_SAME_SET]) { free(buf); return -1; }
        memcpy(e->arena[HI_SFB_REL_SAME_SET], buf + want_ring,
               (size_t)want_arena * sizeof *buf);
        e->arena_n[HI_SFB_REL_SAME_SET] = want_arena;
    } else if (cfg->dev_press) {
        /* A DEVICE PRESSURE'S ARENA IS A PORT-0 FAMILY on CHA X (same) or Y
         * (diff) inside set-half 1 -- not an enumerated table.  Its VAs still
         * go into e->arena[rel]: G7 samples them, and `fwd.dev`'s pressure
         * holder pool WRITES them (ds §3.3).
         *
         * WHICH FAMILY IS THE CELL (ds §3.4).  2^13 over the whole half is 8
         * lines per set: far under 25 ways, so the snoop filter never
         * victimises and the entries leave only when the DCOH runs out of its
         * 4096 lines -- the `cleanevict` control.  2^11 inside a K = 32 band
         * is 64 per set: over 25 ways, so every insert victimises, and 2048 is
         * under 4096 so the DCOH releases nothing itself -- the entry taken is
         * the device's own, which is the cell the victim_owner axis is made
         * of. */
        int k0 = 0;
        while ((1L << k0) < want_arena) k0++;
        if ((1L << k0) != want_arena) {
            free(buf);
            fprintf(stderr, "REFUSED: the device arena (%ld lines) is not a power of two\n", want_arena);
            return -1;
        }
        e->dev_k0 = k0;
        /* ---- THE NONRES ARM'S FAMILY (mixture-resident ds §3.3) ----------
         * The same band, the same sets, --mix-nonres-mult times the lines.
         * It is solved HERE, beside the resident one, because the host arena
         * below has to exclude BOTH families' lines: the pool must meet the
         * device in a shared SET, never on a shared LINE (that is a snoop and
         * an invalidation, a different mechanism). */
        int k0_nr = 0;
        if (cfg->mixres) {
            while ((1L << k0_nr) < cfg->arena_lines_nr) k0_nr++;
            if ((1L << k0_nr) != cfg->arena_lines_nr) {
                free(buf);
                fprintf(stderr, "REFUSED: the nonres family (%ld lines = "
                        "--arena-lines x --mix-nonres-mult %d) is not a power "
                        "of two; a walker family is exactly 2^k lines\n",
                        cfg->arena_lines_nr, cfg->mix_nonres_mult);
                return -1;
            }
            e->dev_k0_nr = k0_nr;
        }
        for (int r = 0; r < cfg->nrels; r++) {
            hi_sfb_rel_t rel = cfg->rels[r];
            const hi_list_filter_t *f = (rel == HI_SFB_REL_DIFF) ? &f_diff : &f_same;
            if (hi_dev_family(e->dev, 0, f->cha, f->set_mask, f->set_val, k0, lf) != 0) {
                free(buf); return -1;
            }
            e->dev_arena[rel] = e->dev->w0;
            e->dev_arena_ok[rel] = 1;
            e->arena[rel] = calloc((size_t)want_arena, sizeof *e->arena[0]);
            if (!e->arena[rel]) { free(buf); return -1; }
            for (long i = 0; i < want_arena; i++)
                e->arena[rel][i] = (volatile uint64_t *)(uintptr_t)hi_dev_va(e->dev, 0, (uint32_t)i);
            e->arena_n[rel] = want_arena;
            /* ---- G14's FIRST HALF (ds §5.3), and it REFUSES rather than
             * degrades.  A family is an affine subspace and its first 2^k
             * members are NOT spread evenly over a band's K sets -- which sets
             * they hit depends on which PA[14:6] bits the kept masks carry.  A
             * set that ends up with fewer than 25 lines is a set the snoop
             * filter never victimises, and those laps would be `cleanevict`
             * cells wearing a `victim` label with nothing downstream able to
             * tell.  So the histogram is MEASURED, never assumed. */
            uint32_t nsets = plat_addr_nsets(&cfg->amap);
            long hmax = -1, hmin = -1;
            if (nsets && nsets <= HI_SFB_MAX_SETS) {
                uint32_t *hist = calloc(nsets, sizeof *hist);
                if (!hist) { free(buf); return -1; }
                hmax = plat_walk_set_hist(&e->dev->map, &e->dev->w0,
                                          (uint32_t)want_arena, hist);
                if (hmax < 0) {
                    free(hist); free(buf);
                    fprintf(stderr, "REFUSED: the arena's per-set histogram "
                            "could not be computed (an address left the "
                            "window?)\n");
                    return -1;
                }
                for (uint32_t i = 0; i < nsets; i++)
                    if (hist[i] && (hmin < 0 || (long)hist[i] < hmin))
                        hmin = (long)hist[i];
                if (cfg->release == HI_SFB_REL_BY_ASSOC) {
                    /* G-B (dcoh_set_assoc ds §5.3), which REPLACES G14's
                     * first half rather than joining it: this arena must be
                     * ONE set holding EXACTLY its 2^k lines, and "at least 32
                     * per set" is both unreachable here (k can be 0) and the
                     * wrong question. */
                    if (!hi_sfb_gate_dev_hist_one(hist, (int)nsets,
                                                  want_arena)) {
                        free(hist); free(buf);
                        fprintf(stderr,
                            "REFUSED: G-B (dcoh_set_assoc ds §5.3): the %s "
                            "arena's %ld lines do not land as ONE set holding "
                            "exactly %ld lines (per-set min %ld, max %ld).  N* "
                            "is the capacity of one host SF set, so a family "
                            "that spans two sets would report the sum of two "
                            "DCOH sets under one set's name -- change "
                            "--same-set-band and re-solve.\n",
                            HI_SFB_REL_NAMES[rel], want_arena, want_arena,
                            hmin, hmax);
                        return -1;
                    }
                } else if (cfg->pin_ways > 0 || cfg->mixres) {
                    /* G14's FIRST HALF, THE EXACT FORM (ds §14.6), which the
                     * mixture-RESIDENT line needs for the same reason the pin
                     * construction does: the device is not there to overflow
                     * the filter by itself, so its family must hold EXACTLY
                     * N_dev in every set of the band and the HOST supplies the
                     * other ways.  The over-subscribed form below belongs to
                     * v2's device-victim line, where the family alone had to
                     * cross the 25 ways -- applying it here would refuse the
                     * construction for being what it is (mixture-resident ds
                     * §3.1).
                     *
                     * The pin form (ds §14.6).  The
                     * OPPOSITE shape of the gate below, and deliberately so.
                     * v2 needed every set OVER-subscribed because the device
                     * had to overflow the filter by itself; v2.1 needs each
                     * set to hold EXACTLY N_dev, because the host supplies the
                     * other ways.  A set with N_dev + 1 is over the DCOH's own
                     * N* and the device starts releasing lines itself -- the
                     * very thing that made v2's `victim` line read 1.99
                     * inserts per op; a set with N_dev - 1 breaks the
                     * P + N_dev >= 26 arithmetic in that set. */
                    int n_dev = (int)(want_arena / cfg->arena_band_k);
                    if (!hi_sfb_gate_dev_hist_exact(hist, (int)nsets,
                                                    cfg->arena_band_k, n_dev)) {
                        free(hist); free(buf);
                        fprintf(stderr,
                            "REFUSED: G14 first half, pin form (ds §14.6): the "
                            "%s arena's %ld lines land %ld..%ld to a set, and "
                            "the pin construction needs EXACTLY %d in each of "
                            "the %d sets of the band.  Over %d the DCOH runs "
                            "out of its own capacity for that set (N* in [4,8), "
                            "dcoh_set_assoc) and releases lines itself, which "
                            "is what f_dev would then be counting; under it the "
                            "set does not reach 26 ways.  Change "
                            "--arena-band-k / --arena-lines and re-solve.\n",
                            HI_SFB_REL_NAMES[rel], want_arena, hmin, hmax,
                            n_dev, cfg->arena_band_k, HI_SFB_N_DEV_MAX);
                        return -1;
                    }
                    /* ---- G23, THE 1:1 BAND (mixture_pressure ds §5.3) -----
                     * The gate above counted HOST snoop-filter sets and it
                     * passed on 2026-08-25 while the family was thrashing in
                     * the device: a DCOH bucket is PA[6] + PA[8..16], so two
                     * sets that differ only in PA[7] are ONE bucket and an
                     * adjacent 32-set band is 16 buckets of 8 against W = 4
                     * (device_cached_not_tracked §12).  Project the SAME
                     * histogram onto the bucket bits and the collapse is
                     * arithmetic -- visible before a single line is touched.
                     *
                     * IT REFUSES ONLY WHEN A 1:1 BAND WAS PROMISED.
                     * --arena-band-bits IS that promise, so a non-zero mask
                     * that does not deliver K buckets is a REFUSAL; a run
                     * that asked for the adjacent band (0) is the `nonres`
                     * negative control, whose whole job is to collapse, and
                     * it is RECORDED instead. */
                    uint32_t *fold = calloc(nsets, sizeof *fold);
                    if (!fold) { free(hist); free(buf); return -1; }
                    int  nbk = 0; long bmax = 0;
                    hi_sfb_bucket_fold(hist, (int)nsets, HI_LISTS_ALLOW_DCOH,
                                       fold, &nbk, &bmax);
                    free(fold);
                    int g23 = hi_sfb_gate_bucket(nbk, bmax, cfg->arena_band_k,
                                                 HI_SFB_N_DEV_MAX);
                    e->arena_bucket_n   = nbk;
                    e->arena_bucket_max = bmax;
                    e->arena_bucket_ok  = g23;
                    if (lf)
                        fprintf(lf, "G23 (1:1 band): the %s arena's %ld lines "
                                "land in %d DCOH buckets (mask 0x%x), at most "
                                "%ld to a bucket against W = %d; band K = %d "
                                "-> %s (--arena-band-bits %d)\n",
                                HI_SFB_REL_NAMES[rel], want_arena, nbk,
                                HI_LISTS_ALLOW_DCOH, bmax, HI_SFB_N_DEV_MAX,
                                cfg->arena_band_k,
                                g23 ? "ok" : (cfg->arena_band_bits ? "FAIL"
                                                                  : "collapsed, RECORDED"),
                                cfg->arena_band_bits);
                    if (!g23 && cfg->arena_band_bits) {
                        free(hist); free(buf);
                        fprintf(stderr,
                            "REFUSED: G23 (mixture_pressure ds §5.3): the %s "
                            "arena's %ld lines project onto %d DCOH buckets "
                            "holding up to %ld lines each, and --arena-band-bits "
                            "%d asked for %d buckets of at most %d.  A bucket "
                            "over %d ways is a family the device cannot hold: "
                            "it thrashes at t_thrash and every host-side "
                            "counter still reads a perfectly ordinary %d lines "
                            "per SF set (device_cached_not_tracked §12).  "
                            "Change --arena-band-bits / --arena-band-k and "
                            "re-solve.\n",
                            HI_SFB_REL_NAMES[rel], want_arena, nbk, bmax,
                            cfg->arena_band_bits, cfg->arena_band_k,
                            HI_SFB_N_DEV_MAX, HI_SFB_N_DEV_MAX, n_dev);
                        return -1;
                    }
                } else if (cfg->arena_band_k
                    && !hi_sfb_gate_dev_hist(hist, (int)nsets,
                                             HI_SFB_G14_SET_MIN)) {
                    free(hist); free(buf);
                    fprintf(stderr,
                        "REFUSED: G14 (ds §5.3): the %s arena's %ld lines land "
                        "as few as %ld to a set, under the %d this cell needs "
                        "to victimise on every insert (25 ways plus headroom). "
                        " The band's family does not pack evenly -- change "
                        "--arena-band-k or --dev-hint (ds §11 item 2) and "
                        "re-solve; running it anyway would label DCOH releases "
                        "as SF victims.\n", HI_SFB_REL_NAMES[rel], want_arena,
                        hmin, HI_SFB_G14_SET_MIN);
                    return -1;
                }
                free(hist);
            }
            if (hmin >= 0 && (e->arena_hist_min < 0 || hmin < e->arena_hist_min))
                e->arena_hist_min = hmin;
            if (hmax > e->arena_hist_max) e->arena_hist_max = hmax;
            char wname[64];
            snprintf(wname, sizeof wname, "walk_arena_%s_%s_p0.txt",
                     HI_SFB_REL_NAMES[rel],
                     cfg->release == HI_SFB_REL_BY_VICTIM ? "victim"
                     : cfg->release == HI_SFB_REL_BY_CLEANEVICT ? "cleanevict"
                     : cfg->release == HI_SFB_REL_BY_ASSOC ? "assoc"
                     : "fwd");
            FILE *wf = plat_report_raw(e->ctx->rep, wname);
            if (wf) { plat_walk_print(&e->dev_arena[rel], wf); fflush(wf); }
            if (lf) fprintf(lf, "walker arena[%s]: 2^%d lines on CHA %d (mask 0x%x val 0x%x), "
                            "m_full %d, base 0x%llx, per-set min %ld max %ld "
                            "(band K = %d, G14 min %d)\n",
                            HI_SFB_REL_NAMES[rel], k0, f->cha,
                            f->set_mask, f->set_val, e->dev->m0_full,
                            (unsigned long long)e->dev_arena[rel].base,
                            hmin, hmax, cfg->arena_band_k,
                            cfg->release == HI_SFB_REL_BY_ASSOC ? -1
                            : cfg->arena_band_k ? HI_SFB_G14_SET_MIN : 0);
            /* ---- THE NONRES ARM'S FAMILY, SOLVED (mixture-resident ds
             * §3.3).  Same filter, same band, k0_nr instead of k0.  It is
             * solved AFTER the resident family's G14/G23 block above, which
             * reads e->dev->w0 -- so the register is borrowed here and put
             * back before anything else looks at it.
             *
             * ITS G23 IS INVERTED AND IT STILL REFUSES.  Every other caller
             * asks "does the family fit"; this one asks "does it provably NOT
             * fit", because a negative control that accidentally fits is a
             * second copy of the main arm wearing the control's name, and
             * nothing downstream could tell.  Both verdicts go in the log and
             * the manifest as numbers, not as a pass/fail. */
            if (cfg->mixres) {
                if (hi_dev_family(e->dev, 0, f->cha, f->set_mask, f->set_val,
                                  k0_nr, lf) != 0) {
                    free(buf); return -1;
                }
                e->dev_arena_nr[rel] = e->dev->w0;
                e->arena_nr[rel] = calloc((size_t)cfg->arena_lines_nr,
                                          sizeof *e->arena_nr[0]);
                if (!e->arena_nr[rel]) { free(buf); return -1; }
                for (long i = 0; i < cfg->arena_lines_nr; i++)
                    e->arena_nr[rel][i] = (volatile uint64_t *)(uintptr_t)
                        hi_dev_va(e->dev, 0, (uint32_t)i);
                e->arena_nr_n[rel] = cfg->arena_lines_nr;
                {
                    uint32_t nsets2 = plat_addr_nsets(&cfg->amap);
                    uint32_t *h2 = NULL, *fold2 = NULL;
                    int  nbk2 = 0; long bmax2 = 0, dmax2 = -1;
                    if (nsets2 && nsets2 <= HI_SFB_MAX_SETS) {
                        h2    = calloc(nsets2, sizeof *h2);
                        fold2 = calloc(nsets2, sizeof *fold2);
                    }
                    if (!h2 || !fold2) {
                        free(h2); free(fold2); free(buf);
                        fprintf(stderr, "REFUSED: could not fold the nonres "
                                "family onto DCOH buckets\n");
                        return -1;
                    }
                    dmax2 = plat_walk_set_hist(&e->dev->map, &e->dev->w0,
                                (uint32_t)cfg->arena_lines_nr, h2);
                    hi_sfb_bucket_fold(h2, (int)nsets2, HI_LISTS_ALLOW_DCOH,
                                       fold2, &nbk2, &bmax2);
                    free(h2); free(fold2);
                    e->nr_bucket_n   = nbk2;
                    e->nr_bucket_max = bmax2;
                    e->nr_set_max    = dmax2;
                    if (lf)
                        fprintf(lf, "nonres family[%s]: %ld lines, per-set max "
                                "%ld, %d DCOH buckets, at most %ld to a bucket "
                                "against W = %d -> %s\n",
                                HI_SFB_REL_NAMES[rel], cfg->arena_lines_nr,
                                dmax2, nbk2, bmax2, HI_SFB_N_DEV_MAX,
                                bmax2 > HI_SFB_N_DEV_MAX ? "thrashes, as the "
                                "control requires" : "FITS -- not a control");
                    if (!(bmax2 > HI_SFB_N_DEV_MAX)) {
                        free(buf);
                        fprintf(stderr,
                            "REFUSED: the nonres arm's %ld-line family holds at "
                            "most %ld lines in a DCOH bucket, which is inside "
                            "W = %d -- it would be RESIDENT, and the negative "
                            "control would be a second copy of the main arm.  "
                            "Raise --mix-nonres-mult (mixture-resident ds "
                            "§3.3)\n", cfg->arena_lines_nr, bmax2,
                            HI_SFB_N_DEV_MAX);
                        return -1;
                    }
                }
                /* Put the resident family back: it is what every later step
                 * (G7's purity sample, the per-cell shadow, the CLST span)
                 * treats as THE arena, and the arm swaps it in per cell. */
                e->dev->w0 = e->dev_arena[rel];
                e->dev->k0 = k0;
            }
            /* v2.1: the HOST's half of the same band (ds §14.3).  It is built
             * HERE, after the family, because it must exclude the family's own
             * lines and aim at exactly the sets the family occupies -- both
             * facts only exist once the family is solved. */
            if (cfg->pin_ways > 0
                && sfb_build_pin(e, cfg, rel, chunks, nch, f, buf, cap, lf) != 0) {
                free(buf);
                return -1;
            }
            /* ---- THE MIXTURE'S SECOND ARENA (mixture-line ds §3.1) --------
             * The 16-core cold-read pool's list, enumerated from the SAME
             * filter the family was solved against, so both halves live in
             * one set-half of one CHA.  It is the pure `alloc.host` line's
             * arena unchanged -- 65536 lines, no band -- because the additive
             * prediction interpolates that line and a different footprint
             * would make the residual carry the difference between two
             * generators instead of the price of an owner crossing.
             *
             * BUILT AFTER THE FAMILY, and for the same reason the pin list
             * is: G-M3 compares the two arenas' per-set histograms, and the
             * family's is only known once it is solved. */
            if (cfg->mix_press) {
                long want_h = cfg->mix_host_lines;
                long mh = hi_lists_enum(&cfg->amap, chunks, nch, f, buf, cap,
                                        NULL);
                if (mh < 0) { free(buf); return -1; }
                if (mh > cap) mh = cap;
                /* ---- THE FAMILY'S OWN LINES ARE NOT HOST-POOL LINES -------
                 * Both lists come out of ONE 1 GiB window through ONE filter
                 * (a run that drives the device has no separate scan pool),
                 * so without this the cold-read pool would read the very
                 * lines port 0 is holding.  That is a host/device conflict on
                 * a shared LINE -- a snoop and an invalidation -- and it is a
                 * different mechanism from the one this line prices, which is
                 * two owners meeting in a shared SET.  ds §3.1: the two
                 * arenas share their sets, not their lines.
                 *
                 * The family is 8192 entries and the candidate list is
                 * ~262144, so the exclusion is a sorted lookup rather than
                 * sfb_build_pin()'s linear scan: that one runs over 128 pin
                 * lines and this one would be 2 x 10^9 compares. */
                volatile uint64_t **fam = NULL;
                /* BOTH FAMILIES ARE EXCLUDED on the resident line, not just
                 * the arm about to run (mixture-resident ds §3.1).  One host
                 * arena serves all three arms -- that is what makes them
                 * differenceable -- so a line the NONRES family walks must be
                 * out of the pool on the RESIDENT arm too, or the arms would
                 * differ by which lines the pool touches as well as by what
                 * the device is doing. */
                long famn = e->arena_n[rel] + e->arena_nr_n[rel];
                if (famn > 0) {
                    fam = malloc((size_t)famn * sizeof *fam);
                    if (!fam) { free(buf); return -1; }
                    memcpy(fam, e->arena[rel],
                           (size_t)e->arena_n[rel] * sizeof *fam);
                    if (e->arena_nr_n[rel] > 0)
                        memcpy(fam + e->arena_n[rel], e->arena_nr[rel],
                               (size_t)e->arena_nr_n[rel] * sizeof *fam);
                    qsort(fam, (size_t)famn, sizeof *fam, cmp_vaddr);
                }
                e->harena[rel] = calloc((size_t)want_h, sizeof *e->harena[0]);
                if (!e->harena[rel]) { free(fam); free(buf); return -1; }
                long taken = 0, skipped_family = 0;
                for (long i = 0; i < mh && taken < want_h; i++) {
                    if (fam && bsearch(&buf[i], fam, (size_t)famn, sizeof *fam,
                                       cmp_vaddr)) { skipped_family++; continue; }
                    e->harena[rel][taken++] = buf[i];
                }
                free(fam);
                if (taken < want_h) {
                    free(buf);
                    fprintf(stderr, "REFUSED: the mixture's HOST arena yields "
                            "%ld usable lines on CHA %d (set-half %d) after "
                            "dropping %ld device-family lines, needs %ld -- "
                            "grow --sfb-bytes\n", taken, f->cha,
                            HI_LISTS_SET_HALF_PRESS, skipped_family, want_h);
                    return -1;
                }
                e->harena_n[rel] = want_h;
                e->mix_overlap_skipped = skipped_family;
                if (lf) fprintf(lf, "mix host arena[%s]: %ld candidates on CHA "
                                "%d (mask 0x%x val 0x%x), took %ld, dropped "
                                "%ld device-family lines\n",
                                HI_SFB_REL_NAMES[rel], mh, f->cha,
                                f->set_mask, f->set_val, want_h,
                                skipped_family);
                /* ---- G-M3, THE DEFINITION OF THE LINE (ds §5.2) ----------
                 * "mixture" means two owners' entries in ONE snoop-filter
                 * set.  A device family that landed in sets the host pool
                 * never reaches is two pure lines running side by side, and
                 * it would come out perfectly ADDITIVE -- which is the
                 * hypothesis under test, so the most convincing possible
                 * version of the wrong answer.  Pure arithmetic over two
                 * histograms, so it REFUSES here, before a line is touched.
                 *
                 * BOTH HISTOGRAMS ARE IN ABSOLUTE SET INDEX: plat_walk_set_hist()
                 * indexes by set, and hi_lists_set_hist_chunks() does too when
                 * its filter leaves every set bit free (mask 0). */
                {
                    uint32_t nsets = plat_addr_nsets(&cfg->amap);
                    if (!nsets || nsets > HI_SFB_MAX_SETS) {
                        free(buf);
                        fprintf(stderr, "REFUSED: G-M3 needs the map's set "
                                "range (got %u sets)\n", nsets);
                        return -1;
                    }
                    uint32_t *hd = calloc(nsets, sizeof *hd);
                    uint32_t *hh = calloc(nsets, sizeof *hh);
                    if (!hd || !hh) { free(hd); free(hh); free(buf); return -1; }
                    hi_list_filter_t f_all = { f->cha, 0u, 0u };
                    long hsets = hi_lists_set_hist_chunks(&cfg->amap, chunks,
                                     nch, e->harena[rel], want_h, &f_all, hh,
                                     (long)nsets, NULL);
                    /* THE POOL'S DENSITY IS THE PROPERTY IT WAS COPIED FOR
                     * (mixture-resident ds §3.1): 64 lines in a 25-way set is
                     * what makes every insert victimise.  An enumeration that
                     * happened to pile the same total onto half the sets would
                     * still pass G-M3's coverage test and be a different
                     * generator, so the histogram is MEASURED and logged. */
                    {
                        long hmn = -1, hmx = -1;
                        for (uint32_t i = 0; i < nsets; i++) {
                            if (!hh[i]) continue;
                            if (hmn < 0 || (long)hh[i] < hmn) hmn = (long)hh[i];
                            if ((long)hh[i] > hmx) hmx = (long)hh[i];
                        }
                        e->mix_host_hist_min = hmn;
                        e->mix_host_hist_max = hmx;
                        if (lf)
                            fprintf(lf, "mix host arena[%s]: per-set min %ld "
                                    "max %ld over %ld sets (the pure "
                                    "alloc.host generator is %d)\n",
                                    HI_SFB_REL_NAMES[rel], hmn, hmx, hsets,
                                    HI_SFB_ALLOC_LINES_PER_SET);
                    }
                    long dmax = plat_walk_set_hist(&e->dev->map,
                                     &e->dev_arena[rel], (uint32_t)want_arena,
                                     hd);
                    int dsets = 0;
                    for (uint32_t i = 0; i < nsets; i++) if (hd[i]) dsets++;
                    int uncovered = -1;
                    int gm3 = (hsets >= 0 && dmax >= 0)
                            && hi_sfb_gate_mix_sets(hd, hh, (int)nsets,
                                                    &uncovered);
                    e->mix_uncovered = uncovered;
                    e->mix_dev_sets  = dsets;
                    e->mix_host_sets = (int)hsets;
                    if (lf)
                        fprintf(lf, "G-M3 (%s): device family touches %d sets, "
                                "host arena %ld; %d device sets have NO host "
                                "line -> %s\n", HI_SFB_REL_NAMES[rel], dsets,
                                hsets, uncovered, gm3 ? "ok" : "FAIL");
                    free(hd); free(hh);
                    if (!gm3) {
                        free(buf);
                        fprintf(stderr,
                            "REFUSED: G-M3 (mixture-line ds §5.2): on %s, %d "
                            "of the device family's %d snoop-filter sets hold "
                            "no host-pool line.  In those sets the two "
                            "generators never meet, so no insert can take the "
                            "other owner's entry -- the line would measure two "
                            "pure pressures side by side and come out "
                            "ADDITIVE for a reason that has nothing to do with "
                            "the mechanism.  Grow --sfb-bytes / --arena-lines "
                            "so the host arena covers every set the family "
                            "reaches.\n", HI_SFB_REL_NAMES[rel], uncovered,
                            dsets);
                        return -1;
                    }
                }
            }
        }
    } else {
        for (int r = 0; r < cfg->nrels; r++) {
            hi_sfb_rel_t rel = cfg->rels[r];
            const hi_list_filter_t *f = (rel == HI_SFB_REL_DIFF) ? &f_diff
                                                                 : &f_same;
            long m = hi_lists_enum(&cfg->amap, chunks, nch, f, buf, cap, NULL);
            if (m < want_arena) {
                free(buf);
                fprintf(stderr, "REFUSED: the %s arena yields %ld lines on "
                        "CHA %d, needs %ld -- grow --sfb-bytes\n",
                        HI_SFB_REL_NAMES[rel], m, f->cha, want_arena);
                return -1;
            }
            e->arena[rel] = calloc((size_t)want_arena, sizeof *e->arena[0]);
            if (!e->arena[rel]) { free(buf); return -1; }
            memcpy(e->arena[rel], buf, (size_t)want_arena * sizeof *buf);
            e->arena_n[rel] = want_arena;
            if (lf)
                fprintf(lf, "list arena[%s]: %ld lines on CHA %d (mask 0x%x "
                        "val 0x%x), took %ld\n", HI_SFB_REL_NAMES[rel], m,
                        f->cha, f->set_mask, f->set_val, want_arena);
        }
    }
    free(buf);

    /* ds §12's per-set budget, on the numbers this run actually resolved.  It
     * REFUSES rather than degrades: a band that cannot fit is an eviction
     * experiment wearing a queueing experiment's name. */
    if (same_set) {
        hi_lists_budget_t b;
        memset(&b, 0, sizeof b);
        b.k_sets        = (uint32_t)cfg->same_set_k;
        b.ring_lines    = e->ring_n;
        b.arena_lines   = e->arena_n[HI_SFB_REL_SAME_SET];
        b.holder_cores  = cfg->nhcpu;
        b.press_cores   = (cfg->press_sf == HI_SFB_SF_ALLOC) ? cfg->npcpu
                                                             : cfg->nccpu;
        b.press_bounded = (cfg->release == HI_SFB_REL_BY_FLUSH
                           || cfg->release == HI_SFB_REL_BY_CLEANEVICT);
        char why[256];
        if (hi_lists_budget_check(&b, why, sizeof why) != 0) {
            fprintf(stderr, "REFUSED: %s\n", why);
            return -1;
        }
        if (lf) fprintf(lf, "ds §12 budget: ok for K=%d\n", cfg->same_set_k);
    }

    /* G7 on every list that will carry traffic. */
    double pmin = 1.0;
    double pr = sfb_purity(e, cfg, e->sfb_ring, e->ring_n, cfg->cha_x, lf, "ring");
    if (pr >= 0.0 && pr < pmin) pmin = pr;
    for (int r = 0; r < HI_SFB_NREL; r++) {
        if (!e->arena_n[r]) continue;
        int cha = (r == HI_SFB_REL_DIFF) ? cfg->cha_y : cfg->cha_x;
        double pa = sfb_purity(e, cfg, e->arena[r], e->arena_n[r], cha, lf,
                               HI_SFB_REL_NAMES[r]);
        if (pa >= 0.0 && pa < pmin) pmin = pa;
    }
    /* The mixture's host arena carries HALF the pressure, so it takes the same
     * hammer as the device family beside it: a host list aimed at another
     * slice would put half the load on a snoop filter nobody is measuring,
     * and the x axis would be a claim about a load that never existed. */
    for (int r = 0; r < HI_SFB_NREL; r++) {
        if (!e->harena_n[r]) continue;
        int cha = (r == HI_SFB_REL_DIFF) ? cfg->cha_y : cfg->cha_x;
        double ph = sfb_purity(e, cfg, e->harena[r], e->harena_n[r], cha, lf,
                               "mix_host");
        if (ph >= 0.0 && ph < pmin) pmin = ph;
    }
    /* The pin list carries traffic too -- P x K RFOs per lap, all of them
     * meant for CHA X -- so it takes the same hammer.  A pin list aimed at
     * another slice would pin ways of a snoop filter nobody is measuring. */
    for (int r = 0; r < HI_SFB_NREL; r++) {
        if (!e->pin_n[r]) continue;
        int cha = (r == HI_SFB_REL_DIFF) ? cfg->cha_y : cfg->cha_x;
        double pp = sfb_purity(e, cfg, e->pin[r], e->pin_n[r], cha, lf, "pin");
        if (pp >= 0.0) e->pin_purity = pp;
        if (pp >= 0.0 && pp < pmin) pmin = pp;
    }
    e->purity_min      = pmin;
    cfg->list_purity_min = pmin;
    cfg->list_calib_s    = now_s() - t0;
    return 0;
}

/* ---- one sfb cell (ds §4.3 step 5, §5, §7) ------------------------------ *
 *
 * A SEPARATE SEQUENCE FROM run_cell(), and deliberately so.  run_cell() is
 * the single-pass extent's: reset the chain, walk it once, and stop when it
 * runs out.  These rows walk a WRAPPING ring, drive an aimed pressure, and
 * run the SAME cell four times over -- once per PMON pass -- because the
 * question needs seven counters on one CHA and a CHA box has four.  Folding
 * that into run_cell() would have meant an `if (sfb)` in most of its 1100
 * lines, and the two sequences would have drifted apart at the first change
 * to either.
 *
 * WHAT ONE CELL IS: (rep, rung, pass, cha_rel).  The row, the press_sf and
 * the press_owner are fixed for the whole invocation -- one process is ONE
 * LINE of the figure -- and cha_rel is the innermost loop so `same` and
 * `diff` are collected trial by trial (hi_sfb.h).
 *
 * Returns 0, 1 on a recoverable failure, 2 on a victim timeout (fatal, same
 * reason as run_cell's). */
/* One DEVICE phase (solo / co-run / recovery): port 1 walks the ring for
 * @warm + @dur seconds, optionally with the holder pool ahead of it, and the
 * merged BSTAT windows become this phase's latency distribution.  Returns 0,
 * or -1 when the device did not launch / end cleanly (the cell is then fatal,
 * like a victim timeout on a host row). */
static int sfb_dev_phase(env_t *e, const hi_interf_pool_t *holder, double warm,
                         double dur, hi_dist_t *o, const char *pass, FILE *lf)
{
    hi_dev_t *d = e->dev;
    _Atomic uint64_t *saved_cur = d->cur_block;
    d->holder   = holder;
    d->warmup_s = warm;
    d->dur_s    = dur;
    d->p0_on    = 0;
    d->p0_mops  = 0.0;
    /* A phase with no holder must not move the SHARED cursor: the next
     * cell's holder pool reads it at start and would chase a stale value
     * (that was 252 late blocks per cell on 2026-08-23). */
    if (!holder) d->cur_block = NULL;
    if (hi_dev_start(d) != 0) { d->cur_block = saved_cur; if (lf) fprintf(lf, "FAILED: hi_dev_start (%s)\n", pass); return -1; }
    int rc = hi_dev_wait(d);
    d->cur_block = saved_cur;
    d->holder = NULL;
    if (rc != 0) { if (lf) fprintf(lf, "FAILED: device phase %s ended badly\n", pass); return -1; }
    hi_dist_ps(d->samp_ps, d->nsamp, o, pass);
    if (lf) fprintf(lf, "%s: device port 1 %llu ops, %llu samples (%llu dropped), p50 %.2f ns, "
                    "ended %s%s\n", pass, (unsigned long long)d->p1_ops,
                    (unsigned long long)d->nsamp, (unsigned long long)d->ndrop, o->p50,
                    tgen_status_str(d->res.p1.status),
                    d->ran_out ? " (RAN OUT of TIMES before STOP)" : "");
    return 0;
}

static int sfb_run_cell(env_t *e, const hi_sfb_cell_t *c, uint32_t *gate_out,
                        double *co_p50_out)
{
    cfg_t            *cfg = e->cfg;
    hi_victim_t      *v   = &g_victim;
    hi_interf_pool_t  hold;
    /* `fwd.dev`'s SECOND holder pool (ds §3.3).  A cell has at most one of the
     * two pressure generators, so at most one of these is ever running. */
    hi_interf_pool_t  phold;
    int               have_hold = 0, have_phold = 0, rc = 0;
    uint32_t          gate = 0;
    char              started[64], ended[64], vt_s[32];
    hi_dist_t         db, dc, da;

    memset(&hold, 0, sizeof(hold));
    memset(&phold, 0, sizeof(phold));
    memset(&db, 0, sizeof(db));
    memset(&dc, 0, sizeof(dc));
    memset(&da, 0, sizeof(da));
    utc_now(started, sizeof(started));

    const hi_sfb_rel_t rel   = c->rel;
    const int          same  = (rel != HI_SFB_REL_DIFF);
    const int          group = sfb_pass_group(cfg, c->pmon_pass);
    /* alloc.dev: the rung is in Mop/s (ds §4.1); its GiB/s image is what G3
     * and the CSV's press_target_gib_s carry, so one x axis serves both.
     *
     * THE MIXTURE'S RUNG IS THE HOST HALF'S GiB/s (mixture-line ds §4.1 as
     * implemented, hi_sfb_mix_dev_mops): it is a host ladder, so no
     * conversion, and the DEVICE half's Mop/s is solved from it and r below.
     * That is what puts the mixture's host share on rungs the pure host line
     * already measured, which is the whole reason the additive prediction
     * never has to extrapolate. */
    const int    dev_press = cfg->dev_press;
    const int    mix       = cfg->mix_press;
    const double rung_gib  = (dev_press && !mix && c->rung_gib_s > 0.0)
                           ? c->rung_gib_s * 1e6 * (double)HI_LINE / (double)(1ULL << 30)
                           : c->rung_gib_s;
    int p0_arm = 0; double p0_mops = 0.0;
    /* ---- THE ARM (mixture-resident ds §3.3), and the two things it decides:
     * whether port 0 runs at all, and WHICH family it walks.  On every other
     * line @mixres is 0 and both read as they always did. */
    const int              mixres = cfg->mixres;
    const hi_sfb_mix_arm_t arm    = mixres ? c->arm : HI_SFB_ARM_HOST_ONLY;
    const int              arm_dev = mixres && arm != HI_SFB_ARM_HOST_ONLY;
    /* The device half's COMMANDED rate this cell, and 0 at the parked rung. */
    double mix_dev_mops = 0.0;
    if (mix && c->rung_gib_s > 0.0
        && hi_sfb_mix_dev_mops(c->rung_gib_s, cfg->mix_ratio,
                               &mix_dev_mops) != 0)
        mix_dev_mops = 0.0;

    /* A new (rep, rung) starts here: forget the per-insert denominator (see
     * env_t.last_rep).  base_ins is NOT forgotten -- the rung-0 baseline is a
     * property of the whole run and G8/G10 compare against it at every rung. */
    if (c->rep != e->last_rep || c->rung_gib_s != e->last_rung) {
        for (int i = 0; i < HI_SFB_NREL; i++) {
            e->pass1_ins[i] = e->pass5_ins[i] = -1.0;
            e->dev_ins_per_op[i] = -1.0;
            /* THE ARM REFERENCES ARE PER (rep, rung) TOO, and for a stronger
             * reason than the insert denominators: differencing an arm against
             * a `host_only` collected at another rung is comparing two points
             * of the x axis and calling the difference a mechanism
             * (mixture-resident ds §4.2). */
            e->mix_host_bps_ref[i] = -1.0;
            e->mix_occ_ref[i]      = -1.0;
        }
        e->last_rep  = c->rep;
        e->last_rung = c->rung_gib_s;
    }

    char name[128];
    if (cfg->mixres)
        /* The arm is the axis of this line, so it belongs in the file name --
         * reading a campaign by cell_seq alone means counting cells to find
         * out which arm a log is. */
        snprintf(name, sizeof(name), "cell.%04d.%s.%s.%s.p%d.rep%d.log",
                 c->cell_seq, HI_SFB_SF_NAMES[cfg->press_sf],
                 HI_SFB_MIX_ARM_NAMES[c->arm], HI_SFB_REL_NAMES[rel],
                 c->pmon_pass, c->rep);
    else
    snprintf(name, sizeof(name), "cell.%04d.%s.%s.p%d.rep%d.log", c->cell_seq,
             HI_SFB_SF_NAMES[cfg->press_sf], HI_SFB_REL_NAMES[rel],
             c->pmon_pass, c->rep);
    /* The same identity the sample sink carries, so a record in
     * raw_data/samples.txt and its cell log match without a lookup table. */
    snprintf(g_hi_cell_label, sizeof(g_hi_cell_label),
             "cell=%d rep=%d group=%s.%s rel=%s pass=%d rung=%.2f",
             c->cell_seq, c->rep, HI_SFB_SF_NAMES[cfg->press_sf],
             HI_SFB_OWN_NAMES[cfg->press_own], HI_SFB_REL_NAMES[rel],
             c->pmon_pass, c->rung_gib_s);
    FILE *lf = plat_report_raw(e->ctx->rep, name);
    if (lf) {
        fprintf(lf, "cell=%d rep=%d press=%s.%s rel=%s pass=%d (%s) rung=%s "
                "cha_x=%d cha_y=%d started=%s\n", c->cell_seq, c->rep,
                HI_SFB_SF_NAMES[cfg->press_sf], HI_SFB_OWN_NAMES[cfg->press_own],
                HI_SFB_REL_NAMES[rel], c->pmon_pass,
                group >= 0 ? BW_PMON_GROUP_NAMES[group] : "none",
                target_str(vt_s, sizeof(vt_s), c->rung_gib_s),
                cfg->cha_x, cfg->cha_y, started);
        fflush(lf);
    }

    /* ---- 1. rebuild the ring's chain and flush it ----------------------- */
    v->seed = cfg->seed * 1000003ull + (uint64_t)c->cell_seq;
    double t_reset = now_s();
    e->walk_shadow_ok = 1;
    /* DROP EVERY DEVICE COPY FIRST, whichever port made it (ds §9 item 6).
     * It used to be gated on the ROW's hint, which missed port 0 entirely: an
     * `alloc.dev(victim)` cell drives RdOwn and leaves its arena E in the
     * device, and the next cell's holder would then pay a CXL link round trip
     * on its first write -- inside the rung-0 baseline every delta is measured
     * against.  It costs one command on a cell that had nothing to drop. */
    if (e->dev && hi_dev_flush(e->dev) != 0 && lf)
        fprintf(lf, "WARN: tgen_ext_flush_host did not report SUCCESS\n");
    if (cfg->sfb_dev) {
        /* The device ring has no chain to rebuild; what a cell needs is the
         * lines OUT of every host cache (the holder rewrites them M from
         * DRAM) and out of the DCOH (an RdShared row left copies there), and
         * ds §4.3 step 5.5's G12: the family the device will walk THIS cell
         * compared against the golden model in shadow, before one AR is
         * issued. */
        for (long i = 0; i < e->ring_n; i++)
            hi_flush_line((void *)(uintptr_t)e->sfb_ring[i]);
        _mm_sfence();
        usleep(50 * 1000);
        cur_publish(0);          /* the holder pool starts from block 0, like LIST_RESET */
        e->walk_shadow_ok = (hi_dev_shadow(e->dev, 1, lf) == 0);
        if (!e->walk_shadow_ok && lf)
            fprintf(lf, "G12: shadow compare MISMATCH -- this cell is gated, no AR issued "
                    "for the ring until the next cell's compare\n");
    } else if (victim_run(v, HI_V_LIST_RESET) != 0) {
        if (lf) fprintf(lf, "FAILED: list reset timed out\n");
        rc = 2;
        goto done;
    }
    t_reset = now_s() - t_reset;

    /* ---- 2. solo_before, on the untouched ring arena --------------------- */
    v->drop_block0 = 0;
    v->dur_s       = cfg->solo_s;
    if (cfg->sfb_dev) {
        if (!e->walk_shadow_ok) { rc = 1; gate |= HI_SFB_GATE_WALK; goto done; }
        if (sfb_dev_phase(e, NULL, 0.0, cfg->solo_s, &db, "solo_before", lf) != 0) {
            rc = 2;
            goto done;
        }
    } else if (victim_run(v, HI_V_RING) != 0) {
        if (lf) fprintf(lf, "FAILED: solo_before timed out\n");
        rc = 2;
        goto done;
    }
    if (!cfg->sfb_dev) hi_dist(v->ticks, v->nsamp, v->hops, &db, "solo_before");

    /* ---- 3. the holder pool, in LIST mode -------------------------------- *
     * `once` per lap, not `redirty`: the pressure never touches the ring's
     * lines (they are in the other half of the sets), so there is nothing to
     * re-dirty against -- one write per line per lap is the contract, and the
     * wrap is what makes it happen again on the next lap (ds §3.3). */
    /* v2.6 F2 (ablation ds §2.2): with `--holder-cpus none` there is no pool,
     * the ring is never written, and the device reads lines that live only in
     * memory.  The cursor still has to advance or the probe would walk a ring
     * nobody is leading -- g_cur_block is published by the probe's own walk in
     * that case (hi_dev's sweep_all), and G2 is not judged because there is no
     * holder that could be late.  The manifest says holder_mode = none so a
     * reader cannot mistake `holder_cores = 0` for a parse accident. */
    if (cfg->holder_none) {
        if (lf) fprintf(lf, "holder pool: NONE (--holder-cpus none, ablation "
                        "ds §2.2) -- the ring is unwritten and every device "
                        "read is served from memory; G2 is not judged\n");
    } else {
        hi_interf_cfg_t hc;
        memset(&hc, 0, sizeof(hc));
        hc.group      = HI_G_AHEAD_WR;
        hc.nthreads   = cfg->nhcpu;
        hc.cpus       = cfg->hcpu;
        hc.wa_blocks  = (uint64_t)cfg->wa_blocks;
        hc.cur_block  = &g_cur_block;
        hc.pin_freq   = 1;
        hc.sweep_all  = 1;
        hc.list       = e->sfb_ring;
        hc.list_lines = (uint64_t)e->ring_n;
        hc.list_block = (uint64_t)cfg->ring_block;
        if (hi_interf_start(&hold, &hc) != 0) {
            fprintf(stderr, "[cell] holder pool failed to start\n");
            if (lf) fprintf(lf, "FAILED: holder hi_interf_start\n");
            rc = 1;
            goto done;
        }
        have_hold = 1;
        hi_interf_release(&hold, -2.0);
        sleepf(0.100);                    /* fill blocks 1..Wa first */
    }

    /* ---- 4c. fwd.dev: the SECOND holder pool (ds §3.3) -------------------
     * The device's reads only HIT CHA X's snoop filter if the arena's lines
     * are M in some core's L2 when port 0 reaches them.  So `fwd.dev` runs a
     * second `ahead` pool with the same contract as the ring's holder -- write
     * the blocks in [cur0+1, cur0+Wa], let go when the reader arrives -- only
     * slaved to PORT 0's cursor instead of the probe's.  It sits on the cores
     * a host pressure would have used; the two never run in one cell. */
    if (dev_press && cfg->press_sf == HI_SFB_SF_FWD && c->rung_gib_s != 0.0) {
        hi_interf_cfg_t pc;
        memset(&pc, 0, sizeof pc);
        pc.group      = HI_G_AHEAD_WR;
        pc.nthreads   = cfg->nphcpu;
        pc.cpus       = cfg->phcpu;
        pc.wa_blocks  = (uint64_t)cfg->wa_blocks;
        pc.cur_block  = &g_cur0_block;
        pc.pin_freq   = 1;
        pc.sweep_all  = 1;
        pc.list       = e->arena[rel];
        pc.list_lines = (uint64_t)e->arena_n[rel];
        pc.list_block = cfg->arena_block;
        atomic_store_explicit(&g_cur0_block, 0, memory_order_release);
        if (hi_interf_start(&phold, &pc) != 0) {
            fprintf(stderr, "[cell] pressure holder pool failed to start\n");
            if (lf) fprintf(lf, "FAILED: pressure holder hi_interf_start\n");
            rc = 1;
            goto done;
        }
        have_phold = 1;
        hi_interf_release(&phold, -2.0);
        sleepf(0.100);                    /* fill blocks 1..Wa first */
    }

    /* ---- 4d. the device pressure: this cell's port-0 arena, shadow first -- */
    /* ---- WHAT ARMS PORT 0.  On every other line it is the rung: a parked
     * rung is a cell with no pressure.  On the mixture-RESIDENT line the
     * device is not the pressure at all -- it is a RESIDENCY (ds §3.2) -- so
     * it runs at every rung including 0, where "the device holds its lines and
     * nobody is taking them" is the arm's own self-witness (G-R1). */
    if (dev_press && (mixres ? arm_dev : c->rung_gib_s != 0.0)) {
        e->dev->w0    = (arm == HI_SFB_ARM_NONRES) ? e->dev_arena_nr[rel]
                                                   : e->dev_arena[rel];
        e->dev->k0    = (arm == HI_SFB_ARM_NONRES) ? e->dev_k0_nr : e->dev_k0;
        e->dev->hint0 = cfg->dev_hint_tgen;
        if (hi_dev_shadow(e->dev, 0, lf) != 0) {
            e->walk_shadow_ok = 0;
            if (lf) fprintf(lf, "G12: port-0 arena shadow MISMATCH -- no pressure issued this cell\n");
        } else {
            p0_arm = 1;
            /* On a pure device line the rung IS Mop/s; on a mixture it is the
             * host half's GiB/s and the device's share was solved above. */
            /* Under serialize the cap is ignored (closed loop, one request
             * in flight), so the resident line commands nothing. */
            p0_mops = mixres ? 0.0
                    : mix ? mix_dev_mops
                    : (c->rung_gib_s < 0.0 ? 0.0 : c->rung_gib_s); /* unpaced = 0 */
        }
        /* The cursor and its consumer are wired only for `fwd.dev`: an
         * `alloc` arena has no holder to keep ahead of it, and publishing a
         * cursor nobody reads would only cost a store per BSTAT window. */
        if (have_phold) {
            e->dev->arena_block  = cfg->arena_block;
            e->dev->cur0_block   = &g_cur0_block;
            e->dev->press_holder = &phold;
        } else {
            e->dev->arena_block  = 0;
            e->dev->cur0_block   = NULL;
            e->dev->press_holder = NULL;
        }
    }

    /* ---- 4. aim the pressure at THIS cell's arena and release it --------- *
     * The pools are spawned once per run (they each cost seconds of pinning
     * and ramping); what changes per cell is WHICH LIST they walk, and both
     * are re-aimed here while they are parked. */
    if (cfg->pin_ways > 0 && e->pair) {
        /* THE PIN POOL RUNS AT EVERY RUNG, RUNG 0 INCLUDED (ds §14.5).  It is
         * not the x axis -- the device's Mop/s is -- it is the CONSTRUCTION,
         * the thing that puts P host ways in each of the band's sets.  Leaving
         * it parked at rung 0 would make that cell a different experiment from
         * the rest of the ladder, and the Delta the figure plots would then
         * carry the pin pool's own cost instead of only the device's victims.
         *
         * Its consumers WRITE (hi_pair.h): a reading consumer would turn each
         * pin line into a two-core S line, and a two-core S line is tracked in
         * the LLC, not in the snoop filter -- the pool would pin nothing. */
        if (hi_pair_set_arena(e->pair, e->pin[rel],
                              (uint64_t)e->pin_n[rel]) != 0) {
            if (lf) fprintf(lf, "FAILED: hi_pair_set_arena (pin)\n");
            rc = 1;
            goto done;
        }
        hi_pair_release2(e->pair, cfg->pin_gib_s, 1);
    }
    if (c->rung_gib_s != 0.0) {
        if (e->pair && cfg->pin_ways == 0) {
            if (hi_pair_set_arena(e->pair, e->arena[rel],
                                  (uint64_t)e->arena_n[rel]) != 0) {
                if (lf) fprintf(lf, "FAILED: hi_pair_set_arena\n");
                rc = 1;
                goto done;
            }
            hi_pair_release2(e->pair, c->rung_gib_s, 0);
        } else if (e->npw > 0) {
            /* THE MIXTURE'S HOST HALF WALKS ITS OWN LIST (mixture-line ds
             * §3.1).  e->arena[] holds the DEVICE family's VAs on any cell
             * with a device pressure -- the pool would then be re-reading the
             * very lines port 0 is walking, which is a shared-arena
             * experiment and not this one. */
            volatile uint64_t **hlist = mix ? e->harena[rel] : e->arena[rel];
            long                hn    = mix ? e->harena_n[rel] : e->arena_n[rel];
            long share = hn / e->npw;
            for (int i = 0; i < e->npw; i++) {
                e->pw[i].list       = hlist + (long)i * share;
                e->pw[i].list_lines = (uint64_t)share;
                e->pw[i].list_pos   = 0;
                e->pw[i].flush      = (cfg->release == HI_SFB_REL_BY_FLUSH);
            }
            hip_release(e->pctl, e->npw, c->rung_gib_s,
                        HI_SFB_ALLOC_CHUNK_LINES * HI_LINE);
        }
    }

    /* ---- 5. program this pass's counters -------------------------------- *
     * AFTER the pools are released and BEFORE the window: plat_cha_program()
     * zeroes every counter, so the window's counts are read from one snapshot
     * at the end rather than from a difference of two -- fewer reads inside
     * the measured region, and no chance of pairing a start snapshot with the
     * wrong end one. */
    int cha_ok = (sfb_program(e, cfg, group) == 0);
    if (!cha_ok && lf)
        fprintf(lf, "WARN: could not program the CHA group for pass %d -- "
                "every counter column of this row stays empty\n", c->pmon_pass);

    /* ---- 6. the co-run walk --------------------------------------------- */
    v->holder   = &hold;
    v->press_ws = NULL;
    v->press_n  = 0;
    v->warmup_s = cfg->warmup_s;
    v->window_s = cfg->window_s;
    if (cfg->sfb_dev) {
        e->dev->holder   = &hold;
        e->dev->p1_on    = 1;
        e->dev->warmup_s = cfg->warmup_s;
        e->dev->dur_s    = cfg->window_s;
        e->dev->p0_on    = p0_arm;
        e->dev->p0_mops  = p0_mops;
        if (hi_dev_start(e->dev) != 0) {
            if (lf) fprintf(lf, "FAILED: hi_dev_start (co_run)\n");
            rc = 2;
            goto done;
        }
    } else {
        /* PORT-0-ONLY (ds §8.5 step 7): the probe is a host thread and the
         * device is only the load, so BOTH start here.  The device goes first
         * so its pressure is already up through the probe's warm-up, and it is
         * given the bin loop's own slack so the load does not stop a
         * millisecond before the probe's window closes -- the numbers G14
         * divides are each measured over their own window, so the extra tail
         * biases nothing. */
        if (cfg->dev_p0_only && p0_arm) {
            e->dev->holder       = NULL;
            e->dev->cur_block    = NULL;    /* port 1 is idle: no ring cursor */
            e->dev->p1_on        = 0;
            e->dev->warmup_s     = cfg->warmup_s;
            e->dev->dur_s        = cfg->window_s + HI_WALK_SLACK_S;
            e->dev->p0_on        = 1;
            e->dev->p0_mops      = p0_mops;
            if (hi_dev_start(e->dev) != 0) {
                if (lf) fprintf(lf, "FAILED: hi_dev_start (port-0-only pressure)\n");
                rc = 2;
                goto done;
            }
        }
        victim_start(v, HI_V_LIST_WALK);
    }

    double tw0 = (cfg->sfb_dev ? now_s() : v->t_cmd) + cfg->warmup_s;
#define SFB_PROBE_DONE() (cfg->sfb_dev ? (e->dev->done != 0 || e->dev->stopping) : (v->done != 0))
    while (now_s() < tw0 && !SFB_PROBE_DONE()) sleepf(0.002);

    hi_interf_counts_t kh0, kh1;
    hi_pair_counts_t   q0, q1;
    bw_vcore_res_t     vc0, vc1;
    bw_imc_res_t       imc0, imc1;
    memset(&kh0, 0, sizeof(kh0)); memset(&kh1, 0, sizeof(kh1));
    memset(&q0, 0, sizeof(q0));   memset(&q1, 0, sizeof(q1));
    memset(&vc0, 0, sizeof(vc0)); memset(&vc1, 0, sizeof(vc1));
    int vc_ok0 = 0, vc_ok1 = 0, imc_ok0 = 0, imc_ok1 = 0;

    if (!cfg->holder_none) hi_interf_snap(&hold, &kh0);
    if (e->pair) hi_pair_snap(e->pair, &q0);
    if (e->vcore) vc_ok0 = (bw_vcore_read(e->vcore, &vc0) == 0);
    if (e->imc)   imc_ok0 = (bw_imc_read(e->imc, &imc0) == 0);
    /* The CLST witness, bracketed exactly like the CHA counters so its rate
     * and theirs are over one window (ds §14.11 item 19). */
    clst_mon_counts_t cc0, cc1;
    memset(&cc0, 0, sizeof cc0); memset(&cc1, 0, sizeof cc1);
    uint64_t clst_snp0 = 0, clst_snp1 = 0;
    uint64_t clst_tk0 = 0, clst_tk1 = 0;      /* G18c: the shared timer        */
    /* RE-ARM THE CAPTURE CHANNELS HERE, and this is not belt-and-braces.
     * hi_dev issues TGEN_SOFT_RESET on every launch, and the monitor's global
     * timer keeps free-running across it while the capture channels do not
     * come back -- which reads, in every counter, as "nothing happened".
     * Measured 2026-08-25: armed before the cells, the monitor reported
     * total_frames = 0 for a whole run in which the device thrashed its own
     * cache at 1.8 inserts per op.  So the START has to happen AFTER the
     * device is already running, which is here: warm-up is over and the
     * shutter has not opened yet. */
    if (e->clst && e->clst_mem_ok
        && clst_monitor_enable(&e->clst_mem, 1) != 0) {
        /* A re-arm that did not go through leaves the rings holding the last
         * cell's beats and the counters frozen, so this cell's CLST deltas
         * are NOT "no snoops" -- they are "no capture".  Count it, void the
         * columns, and let the run-level check below stop the campaign. */
        e->clst_rearm_fail++;
        gate |= HI_SFB_GATE_CLST;
    }
    if (e->clst) { clst_mon_counts(e->clst, &cc0); clst_snp0 = clst_mon_snoops(e->clst); }
    /* G18c (2026-08-26): the monitor's shared timer AT WINDOW OPEN, to be read
     * again at window close.  G18 proves the monitor works AFTER the co-run;
     * this is the only thing that proves it was still capturing DURING it, and
     * the two are different claims -- the re-arm above exists precisely
     * because a TGEN reset takes the capture channels down while this timer
     * keeps free-running, so nothing else in the cell would notice.
     *
     * It matters because the reading rests on it: an in-window
     * dev_snpinv_per_s of 0 is a RESULT if the monitor was up and a BLIND SPOT
     * if it was not, and those are opposite conclusions about whether the host
     * tracks the device.  Two MMIO reads per cell, outside the shutter. */
    if (e->clst && e->clst_mem_ok) clst_global_read_timer(&e->clst_mem, &clst_tk0);
    /* THE FRESHNESS WITNESS (ds 2026-08-25-device-tracked-driver §3.4) runs
     * exactly over the shutter window, at EVERY rung -- rung 0 is its own
     * negative control (G21: pokes on lines nobody holds must count nothing). */
    hi_poke_t pk; memset(&pk, 0, sizeof pk);
    int poke_on = 0;
    if (cfg->poke_us > 0 && dev_press && e->arena_n[rel] > 0) {
        if (hi_poke_start(&pk, e->arena[rel], e->arena_n[rel], cfg->poke_cpu,
                          (unsigned)cfg->poke_us) == 0) poke_on = 1;
        else if (lf) fprintf(lf, "WARN: the poke thread did not start -- the "
                             "freshness witness is OFF for this cell\n");
    }
    /* THE SHUTTER IS THE WINDOW.  Counters were zeroed by the program above
     * and count only while the shutter is open, so [open, close] IS the
     * measured region -- no start snapshot to subtract, and nothing outside
     * the window can contribute. */
    if (cha_ok) plat_cha_shutter(e->chah, 0);
    uint64_t lines0 = press_lines_now(e);
    double   t0 = now_s(), tprev = t0;
    uint64_t lprev = lines0;

    double bins[HI_MAX_BINS];
    int    nbins = 0;
    while (!SFB_PROBE_DONE()) {
        double tb = now_s();
        while (!SFB_PROBE_DONE() && now_s() - tb < HI_BIN_S) sleepf(0.005);
        double   tn = now_s();
        uint64_t ln = press_lines_now(e);
        if (nbins < HI_MAX_BINS && tn - tprev > 0.5 * HI_BIN_S)
            bins[nbins++] = (double)(ln - lprev) * (double)HI_LINE
                            / (tn - tprev) / (double)(1ULL << 30);
        lprev = ln;
        tprev = tn;
        if (tn - t0 > cfg->window_s + HI_WALK_SLACK_S) break;
    }
    double   t1     = now_s();
    double   poke_s = 0.0;
    uint64_t poke_n = poke_on ? hi_poke_stop(&pk, &poke_s) : 0;
    uint64_t lines1 = press_lines_now(e);
    if (cha_ok) plat_cha_shutter(e->chah, 1);
    plat_cha_snap_t snap;
    memset(&snap, 0, sizeof(snap));
    if (cha_ok) plat_cha_snap(e->chah, &snap);
    if (!cfg->holder_none) hi_interf_snap(&hold, &kh1);
    if (e->pair) hi_pair_snap(e->pair, &q1);
    if (e->vcore) vc_ok1 = (bw_vcore_read(e->vcore, &vc1) == 0);
    if (e->imc)   imc_ok1 = (bw_imc_read(e->imc, &imc1) == 0);
    if (e->clst) { clst_mon_counts(e->clst, &cc1); clst_snp1 = clst_mon_snoops(e->clst); }
    if (e->clst && e->clst_mem_ok) clst_global_read_timer(&e->clst_mem, &clst_tk1);
    /* G18c's verdict: a frozen timer means this cell's CLST columns are "no
     * capture" and must not be read as "no snoop" -- the same bit the re-arm
     * failure sets, for the same reason. */
    if (e->clst && e->clst_mem_ok && clst_tk1 <= clst_tk0)
        gate |= HI_SFB_GATE_CLST;

    uint64_t samples, dropped, late_blocks, final_block;
    int      buf_full;
    /* PORT 0's RATE OVER THE MEASURED WINDOW, SAVED HERE (results index, the
     * `dev_ops_per_s` gap).  On a DEVICE PROBE row the recovery phase in step
     * 8 runs the device again through sfb_dev_phase(), and hi_dev's run zeroes
     * p0_ops_win / p0_win_s at the top -- so reading them at the bottom of the
     * cell, where G14 and f_dev need them, found 0 and left the column empty
     * on all 96 rows of both interD runs.  The host rows never hit it: their
     * recovery is a host walk and nothing touches the device.  Read it while
     * it still describes THIS cell's co-run window. */
    double p0_win_ops = -1.0, p0_win_s = -1.0;
    if (cfg->sfb_dev) {
        int drc = hi_dev_wait(e->dev);
        if (e->dev->p0_win_s > 0.0) {
            p0_win_ops = (double)e->dev->p0_ops_win;
            p0_win_s   = e->dev->p0_win_s;
        }
        e->dev->holder = NULL;
        if (drc != 0) {
            if (lf) fprintf(lf, "FAILED: the device co-run phase ended badly\n");
            rc = 2;
            goto done;
        }
        samples     = e->dev->nsamp;
        dropped     = e->dev->ndrop;
        late_blocks = e->dev->late_blocks;
        final_block = e->dev->final_block;
        buf_full    = e->dev->buf_full;
        if (lf && p0_arm) fprintf(lf, "co_run: device port %d %s (alloc.dev, RdShared, %.0f Mop/s cap) "
                                  "%llu ops, ended %s, cnt_ok=%d (trio cnt %u, req mod 2^k0 %u, req mod 2^24 %u)\n",
                                  e->dev->arena_port,
                                  e->dev->arena_serialize ? "serialize" : "pressure", p0_mops,
                                  (unsigned long long)e->dev->p0_ops_total,
                                  tgen_status_str(e->dev->arena_port ? e->dev->res.p1.status
                                                                     : e->dev->res.p0.status),
                                  e->dev->walk_p0_cnt_ok,
                                  e->dev->hw_cnt0, (unsigned)(e->dev->p0_ops_total & ((1u << e->dev->k0) - 1u)),
                                  (unsigned)(e->dev->p0_ops_total & 0xFFFFFFu));
        if (lf) fprintf(lf, "co_run: device port 1 %llu ops, ended %s%s, walk_acc_ok=%d "
                        "(hw acc %016llx golden %016llx); poller %llu windows, max %.0f us / "
                        "%llu ops, cursor jumps>=2: %llu\n",
                        (unsigned long long)e->dev->p1_ops,
                        tgen_status_str(e->dev->res.p1.status),
                        e->dev->ran_out ? " (RAN OUT of TIMES before STOP)" : "",
                        e->dev->walk_acc_ok, (unsigned long long)e->dev->hw_acc1,
                        (unsigned long long)e->dev->golden_acc1,
                        (unsigned long long)e->dev->nwin, e->dev->win_max_s * 1e6,
                        (unsigned long long)e->dev->win_max_ops,
                        (unsigned long long)e->dev->jumps2);
    } else {
        int vrc = victim_wait(v);
        /* THE PROBE STOPS FIRST, THEN THE LOAD (ds §8.5 step 7).  The device
         * thread issues its own STOP_BOTH at the end of its window, so joining
         * it is not a wait for the hardware -- but it must be joined before
         * the next cell touches e->dev, and it must be joined even when the
         * probe failed, or the thread outlives the cell. */
        if (cfg->dev_p0_only && p0_arm) {
            if (hi_dev_wait(e->dev) != 0 && lf)
                fprintf(lf, "WARN: the port-0 pressure phase ended badly\n");
            e->dev->press_holder = NULL;
            if (lf) fprintf(lf, "co_run: device port %d %s (%s, %s, %.0f Mop/s cap) "
                            "%llu ops in the window over %.3f s, %llu total, "
                            "ended %s, cnt_ok=%d, ran_out=%d\n",
                            e->dev->arena_port,
                            e->dev->arena_serialize ? "serialize" : "pressure",
                            HI_SFB_SF_NAMES[cfg->press_sf],
                            HI_SFB_HINT_NAMES[cfg->press_hint],
                            p0_mops, (unsigned long long)e->dev->p0_ops_win,
                            e->dev->p0_win_s,
                            (unsigned long long)e->dev->p0_ops_total,
                            tgen_status_str(e->dev->arena_port ? e->dev->res.p1.status
                                                               : e->dev->res.p0.status),
                            e->dev->walk_p0_cnt_ok, e->dev->arena_ran_out);
        }
        if (vrc != 0) {
            if (lf) fprintf(lf, "FAILED: co-run walk timed out\n");
            rc = 2;
            goto done;
        }
        samples     = v->nsamp;
        dropped     = v->ndrop;
        late_blocks = v->late_blocks;
        final_block = v->final_block;
        buf_full    = v->buf_full;
    }
    if (lf) {
        if (e->clst)
            fprintf(lf, "G18c (monitor up during the window): shared timer "
                    "%llu -> %llu over the %.3f s shutter -> %s\n",
                    (unsigned long long)clst_tk0, (unsigned long long)clst_tk1,
                    cfg->window_s,
                    clst_tk1 > clst_tk0
                      ? "RUNNING -- an in-window CLST zero is a measurement"
                      : "FROZEN -- the capture channels went down inside the "
                        "co-run, so every in-window CLST number is void");
        if (cfg->poke_us > 0)
            fprintf(lf, "poke: n=%llu over %.3f s = %.0f/s (period %u us, cpu %d) -> %s\n",
                    (unsigned long long)poke_n, poke_s,
                    poke_s > 0.0 ? (double)poke_n / poke_s : 0.0,
                    (unsigned)cfg->poke_us, cfg->poke_cpu,
                    !poke_on ? "off"
                    : hi_poke_rate_ok(poke_n, poke_s, (unsigned)cfg->poke_us) ? "G19 ok"
                                                                             : "G19 FAIL");
        else
            fprintf(lf, "poke: off\n");
    }
    v->holder = NULL;

    /* ---- 7. park, then summarise ---------------------------------------- */
    if (e->pair) { if (hi_pair_park(e->pair) != 0) gate |= HI_GATE_PARK_TIMEOUT; }
    else if (e->npw > 0) { if (hip_park(e->pctl, e->pw, e->npw) != 0)
                               gate |= HI_GATE_PARK_TIMEOUT; }
    hi_interf_counts_t kh;
    if (cfg->holder_none) {
        /* F2: no pool was started, so there is nothing to park, snap or stop
         * -- and `hold` is an uninitialised local.  kh stays zeroed, which is
         * what the CSV's holder columns should read for a line that had no
         * holders. */
        memset(&kh, 0, sizeof kh);
    } else {
        if (hi_interf_park(&hold) != 0) gate |= HI_GATE_PARK_TIMEOUT;
        hi_interf_snap(&hold, &kh);
        hi_interf_stop(&hold);
    }
    have_hold = 0;
    if (have_phold) {
        if (hi_interf_park(&phold) != 0) gate |= HI_GATE_PARK_TIMEOUT;
        hi_interf_stop(&phold);
        have_phold = 0;
        e->dev->press_holder = NULL;
    }
    if (cfg->sfb_dev) hi_dist_ps(e->dev->samp_ps, e->dev->nsamp, &dc, "co_run");
    else              hi_dist(v->ticks, v->nsamp, v->hops, &dc, "co_run");

    /* ---- 7b. G18: THE CLST WITNESS PROVES ITSELF (ds §14.11 item 19) -----
     *
     * A ZERO FROM AN UNPROVEN INSTRUMENT IS NOT EVIDENCE, and this instrument
     * has form: the CLST H2D COUNT read 0 through an entire era of runs on
     * corners where a snoop provably happened (the count-register era, before
     * the unified trace).  So before any cell's zero is allowed to mean "the
     * host never invalidated the device", the monitor is made to catch one
     * invalidation that is guaranteed to exist.
     *
     * The guarantee: the probe core STORES to lines the device is holding in
     * E right now.  That is a host RFO on a device-owned line -- the host home
     * MUST snoop-invalidate the device before it can grant the write, and the
     * DCOH's copy goes valid -> I, which is exactly the beat this run is
     * counting.  If the counter does not move here, it would not have moved
     * for a capacity back-invalidate either, and every zero in this run is
     * void rather than negative.
     *
     * ONCE PER RUN, after the window has closed and before the cell-end flush,
     * so it costs one store burst and perturbs no measurement.  The device
     * re-fetches these lines at the next cell's start like any other. */
    if (e->clst && e->clst_selftest < 0 && p0_arm && e->arena_n[rel] > 0) {
        clst_mon_counts_t s0, s1;
        /* RE-ARM AND PROVE THE MONITOR IS ALIVE FIRST (2026-08-26).  This test
         * runs AFTER hi_dev_wait(), which STOPs the generator and disarms the
         * walker -- and the re-arm 300 lines above exists precisely because a
         * TGEN reset takes the capture channels down while the shared timer
         * keeps free-running.  Without this, the burst below is a store into a
         * monitor that stopped somewhere in the co-run, and its `+0` means
         * "no capture", which is the one answer this gate exists to exclude.
         *
         * MEASURED: every arm of tracked2x2 (2026-08-25, all five, both ports,
         * both modes) and the first two mixture runs reported total_frames +0
         * here.  Re-arming first is what makes the number a result.
         *
         * SAFE HERE: the cell's own CLST columns were snapshotted at window
         * close, well above; a RESET now cannot touch them. */
        int rearm_ok = e->clst_mem_ok
                    && clst_monitor_enable(&e->clst_mem, 1) == 0;
        uint64_t tk0 = 0, tk1 = 0;
        if (e->clst_mem_ok) {
            clst_global_read_timer(&e->clst_mem, &tk0);
            usleep(1000);
            clst_global_read_timer(&e->clst_mem, &tk1);
        }
        int alive = (tk1 != tk0);
        clst_mon_counts(e->clst, &s0);
        long n = e->arena_n[rel] < 16 ? e->arena_n[rel] : 16;
        for (long i = 0; i < n; i++)
            *(volatile uint8_t *)((char *)(uintptr_t)e->arena[rel][i]
                                  + HI_STORE_OFF) = 0xA5;
        _mm_sfence();
        /* 300 ms, the same settle device_arm.c's positive control uses between
         * the op and the read.  2 ms was not enough for the poll thread to
         * drain the ring, and a self-test that reads too early fails for the
         * wrong reason -- which is worse than not having one. */
        usleep(300000);
        clst_mon_counts(e->clst, &s1);
        e->clst_selftest = (long)(s1.host_valid_to_i - s0.host_valid_to_i);
        /* THREE OUTCOMES, NOT TWO, and the difference is the whole point:
         *   monitor stopped        -> the test says nothing (and neither do
         *                             this run's CLST columns);
         *   running, counter moved -> the monitor CAN see it;
         *   running, counter still -> the host really did not snoop. */
        const char *verd = !alive
            ? "VOID -- the monitor's shared timer is FROZEN, so this proves "
              "nothing about tracking (and neither do this run's CLST columns)"
            : e->clst_selftest > 0
            ? "ok -- the monitor CAN see a host->device invalidation"
            : "FAIL -- the monitor is RUNNING and saw nothing, so every CLST "
              "zero in this run is a measurement, not a blind spot";
        if (lf) fprintf(lf, "G18 (CLST self-witness): %ld host stores to "
                        "device-held family lines -> host_valid_to_i +%ld, "
                        "host_events +%llu, total_frames +%llu; re-arm %s, "
                        "shared timer %llu -> %llu over 1 ms (%s) -> %s\n",
                        n, e->clst_selftest,
                        (unsigned long long)(s1.host_events - s0.host_events),
                        (unsigned long long)(s1.total_frames - s0.total_frames),
                        rearm_ok ? "ok" : "FAILED",
                        (unsigned long long)tk0, (unsigned long long)tk1,
                        alive ? "RUNNING" : "FROZEN", verd);
        printf("[clst] G18 self-witness: %ld host stores to device-held lines "
               "-> host_valid_to_i +%ld, timer %s -> %s\n", n, e->clst_selftest,
               alive ? "RUNNING" : "FROZEN",
               !alive ? "VOID (monitor stopped)"
                      : e->clst_selftest > 0 ? "ok" : "FAIL (no snoop seen)");
        /* clst_ok must mean "the monitor was proven able to see it".  A frozen
         * monitor is not a pass and is not a negative either. */
        if (!alive) e->clst_selftest = 0;
    }

    /* ---- 8. recovery, on the ring arena ---------------------------------- */
    v->dur_s = cfg->recovery_s;
    if (cfg->sfb_dev) {
        /* The host rows recover on a SEPARATE solo arena; the device has one
         * ring, and after the co-run its lines sit M in the holders' L2s --
         * a recovery read would be a forward, not the solo's DRAM read.
         * Flush them back to memory first, so recovery and solo measure the
         * same thing. */
        for (long i = 0; i < e->ring_n; i++)
            hi_flush_line((void *)(uintptr_t)e->sfb_ring[i]);
        _mm_sfence();
        usleep(50 * 1000);
        if (sfb_dev_phase(e, NULL, 0.0, cfg->recovery_s, &da, "recovery", lf) != 0) {
            rc = 2;
            goto done;
        }
    } else if (victim_run(v, HI_V_RING) != 0) {
        if (lf) fprintf(lf, "FAILED: recovery timed out\n");
        rc = 2;
        goto done;
    }
    if (!cfg->sfb_dev) hi_dist(v->ticks, v->nsamp, v->hops, &da, "recovery");

    /* ---- 9. derived quantities ------------------------------------------ */
    {
    double window_s = t1 - t0;
    double press_bw = window_s > 0.0
                    ? (double)(lines1 - lines0) * (double)HI_LINE / window_s
                      / (double)(1ULL << 30) : 0.0;
    double delta    = dc.p50 - db.p50;
    double probe_bw = window_s > 0.0
                    ? (cfg->sfb_dev
                       ? (double)e->dev->p1_ops * (double)HI_LINE
                       : (double)samples * (double)cfg->hops * (double)HI_LINE)
                      / window_s / (double)(1ULL << 30) : 0.0;
    /* ---- THE MIXTURE'S TWO ACHIEVED RATES (mixture-line ds §2, §7) -------
     * @press_bw above is the HOST half's, in GiB/s, from the pool's own line
     * counter over the shutter window.  The device half's comes from port 0's
     * AR-fire counter (dev_ops_per_s, computed below in the same window), and
     * the two are kept apart all the way to the CSV because G-M1 judges each
     * against ITS OWN command -- a sum can be right while the split is wrong.
     *
     * What the FIGURE plots is their sum: press_achieved_gib_s is the x axis
     * of every line in the panel, and a mixture that reported only half of
     * its load would sit at the wrong x against the two pure lines it is
     * compared with (ds §3.2).  Filled in after dev_ops_per_s exists. */
    double mix_bps_host = window_s > 0.0
                        ? (double)(lines1 - lines0) * (double)HI_LINE / window_s
                        : 0.0;
    double mix_bps_dev  = -1.0;   /* set once dev_ops_per_s is known         */
    /* ---- THE RESIDENT LINE'S FOUR DERIVED NUMBERS (mixture-resident ds §5.4)
     * All four hang off ONE reading, the device's closed-loop time per op,
     * because no host-side counter on this rig sees the device's re-fetch
     * (the zero-PRQ anomaly).  -1 = not measured, and the CSV writes EMPTY --
     * a 0 in dev_miss_frac would say "the device never missed", which is the
     * result this line is looking for and must never be produced by a cell
     * that simply had the device parked. */
    double t_op_ns       = -1.0;
    double dev_miss_frac = -1.0;
    double dev_miss_per_s = -1.0;
    double f_dev_lb      = -1.0;
    double press_bw_csv = press_bw;
    double pair_stall = -1.0;
    uint64_t pair_torn = 0;
    if (e->pair && window_s > 0.0) {
        double avail_ns = window_s * 1e9 * (double)e->pair->npairs;
        pair_stall = avail_ns > 0.0
                   ? (double)(q1.consumer_stall_ns - q0.consumer_stall_ns)
                     / avail_ns : 0.0;
        pair_torn = q1.torn_lines - q0.torn_lines;
    }
    /* ---- the PIN POOL's achieved rate, and G17 (ds §14.6) ----------------
     * ONE RFO PER LINE PER TOUCH, from either side: the holder's write and
     * the consumer's store are each an RFO that lands on CHA X and refreshes
     * that line's snoop-filter entry.  So the pool's useful rate is the SUM of
     * the two line counts, and the bytes it is commanded in are the CONSUMER's
     * alone -- hence the / 2 when converting back to compare with the target.
     *
     * MEASURED OVER THE SHUTTER WINDOW, not over the cell: q0 and q1 bracket
     * exactly the region the counters counted, so the pin rate and the device
     * rate this row divides by are quantities from the same window. */
    double   pin_rfo_per_s = -1.0;
    uint64_t pin_torn = 0;
    if (cfg->pin_ways > 0 && e->pair && window_s > 0.0) {
        uint64_t rfos = (q1.consumer_lines - q0.consumer_lines)
                      + (q1.holder_lines   - q0.holder_lines);
        pin_rfo_per_s = (double)rfos / window_s;
        pin_torn      = q1.torn_lines - q0.torn_lines;
        double got = pin_rfo_per_s * (double)HI_LINE / 2.0
                   / (double)(1ULL << 30);
        if (cfg->pin_gib_s > 0.0) {
            double r = got / cfg->pin_gib_s;
            if (r < 0.95 || r > 1.05) gate |= HI_GATE_PRESS_RATE;    /* G17 */
            if (lf) fprintf(lf, "G17 (pin rate): %.3f GiB/s achieved against "
                            "%.3f commanded (ratio %.3f), %llu RFO/s, torn "
                            "%llu -> %s\n", got, cfg->pin_gib_s, r,
                            (unsigned long long)pin_rfo_per_s,
                            (unsigned long long)pin_torn,
                            (gate & HI_GATE_PRESS_RATE) ? "FAIL" : "ok");
        } else if (lf) {
            /* --pin-gib-s 0 is the static-pin point of the pin-rate smoke:
             * the pool holds its lines but never touches them again, so its
             * entries AGE and the filter's victim stops being the device's.
             * There is no rate to gate; the reading IS the datum. */
            fprintf(lf, "G17 (pin rate): NOT JUDGED -- --pin-gib-s 0, the pool "
                    "is parked (the static-pin point, ds §14.5 step 3); "
                    "achieved %.3f GiB/s\n", got);
        }
        if (pin_torn > 0) gate |= HI_GATE_PRESS_RATE;
    }

    /* G1, the forwarding witness: the probe's own core counters.  It is
     * judged on EVERY cell here, unlike the ldir rows -- the pressure never
     * touches the probe's lines, so a fall in the forward count is not a
     * result but a broken construction (ds §5.3 G1). */
    double fwd_hop = -1.0, fr_fwd = -1.0, fr_none = -1.0, fr_dram = -1.0;
    uint64_t vce[4] = { 0, 0, 0, 0 };
    int vc_net_ok = vc_ok0 && vc_ok1;
    if (cfg->sfb_dev) vc_net_ok = 0;          /* no core counters: fwd_* stay EMPTY */
    if (vc_net_ok) {
        vce[0] = vc1.offc_occ - vc0.offc_occ;
        vce[1] = vc1.offc_ins - vc0.offc_ins;
        vce[2] = vc1.clk      - vc0.clk;
        vce[3] = vc1.l1d_pend - vc0.l1d_pend;
        double loads = (double)samples * (double)cfg->hops;
        /* --vcore-set offcore repurposes these four counters (egress ds
         * §13.3), so NONE of them is an XSNP/REMOTE class: fwd_* must stay
         * EMPTY rather than be computed from the wrong events.  vce[] is
         * still filled -- the raw deltas ARE the reading P8 wants. */
        if (loads > 0.0 && cfg->vcore_set != BW_VCORE_SET_OFFCORE) {
            if (cfg->vcore_set == BW_VCORE_SET_REMOTE) {
                fwd_hop = (double)(vce[0] + vce[1]) / loads;
                fr_fwd  = (double)vce[0] / loads;
                fr_none = (double)vce[1] / loads;
                fr_dram = (double)vce[2] / loads;
            } else {
                fwd_hop = (double)vce[0] / loads;
                fr_fwd  = (double)vce[0] / loads;
                fr_none = (double)(vce[1] + vce[2]) / loads;
                fr_dram = (double)vce[3] / loads;
            }
        }
    }

    /* ---- 10. the per-CHA counters (ds §5.1) ------------------------------ *
     * ONE snapshot, three cells read out of it: the snoop filter under test
     * (X, on the HOME socket), the requester-side slice (X', same index,
     * other socket -- the PA->CHA hash is requester-invariant on this rig, so
     * a line's slice INDEX is the same on both boxes), and the control (Y).
     *
     * The counters were zeroed at program time (sfb_program() reprograms EVERY
     * cell for exactly this reason) and ran only while the shutter was open,
     * so these ARE the window's counts and nothing is subtracted.  The `zero`
     * snapshot below is not a measurement -- it is how plat_cha_delta() is
     * asked for "the masked value of @snap". */
    double cx[PLAT_CHA_SLOTS] = { 0, 0, 0, 0 };
    double cq[PLAT_CHA_SLOTS] = { 0, 0, 0, 0 };
    double cy[PLAT_CHA_SLOTS] = { 0, 0, 0, 0 };
    double s0e[PLAT_CHA_SLOTS] = { 0, 0, 0, 0 };
    double s1e[PLAT_CHA_SLOTS] = { 0, 0, 0, 0 };
    if (cha_ok) {
        plat_cha_snap_t zero;
        plat_cha_delta_t d;
        memset(&zero, 0, sizeof(zero));
        plat_cha_delta(&zero, &snap, &d);
        for (int k = 0; k < PLAT_CHA_SLOTS; k++) {
            cx[k]  = (double)plat_cha_at(&d, cfg->home_sock, cfg->cha_x, k);
            cq[k]  = (double)plat_cha_at(&d, cfg->req_sock,  cfg->cha_x, k);
            cy[k]  = (double)plat_cha_at(&d, cfg->home_sock, cfg->cha_y, k);
            s0e[k] = (double)plat_cha_sum(&d, 0, k);
            s1e[k] = (double)plat_cha_sum(&d, 1, k);
        }
        /* THE LONG-FORMAT COUNTER SINK (ds 2026-08-25 update §7).  schema 5's
         * column set is frozen and has six named counter columns, which was
         * enough while every pass was one of four; the census runs up to
         * thirty-one more, half of them per-CHA over all thirty-two boxes.  So
         * every census reading goes out here instead, one row per counter, and
         * result.csv keeps reproducing byte for byte -- which is what gate U9
         * judges. */
        sfb_write_pass_rows(e, cfg, c, &d, group, window_s);
        /* The human-readable half of the same data. The rung index is looked
         * up rather than stored on the cell because hi_sfb_cell_t is a frozen
         * struct and the rung VALUE is what it carries. */
        if (e->summ) {
            int ri = -1;
            for (int i = 0; i < cfg->nvtgt; i++)
                if (cfg->vtgt[i] == c->rung_gib_s) { ri = i; break; }
            for (int k = 0; k < PLAT_CHA_SLOTS; k++)
                sfb_summ_add(e->summ, c->pmon_pass, ri, c->rel, k, cx[k], cy[k]);
        }
    }

    /* Passes 1 and 5 are the only passes that count inserts, and both run
     * before 2/3/4 within a (rep, rung) (hi_sfb_plan's order), so between them
     * they publish the denominators the other three passes divide by.
     *
     * THEY COUNT DIFFERENT QUEUES.  Pass 1 is filtered to the queue the PROBE
     * arrives on (§5.1); pass 5, on a line that needs one, to the queue the
     * PRESSURE arrives on.  Which of the two -- or their sum -- is the right
     * denominator depends on the numerator, and `denom` / `denom_all` below
     * are that distinction. */
    const int wq           = sfb_witness_q(cfg);   /* -1: pass 1 witnesses  */
    const int witness_pass = (wq >= 0 && e->plan_has_pass5) ? 5 : 1;
    const int ins_pass     = (c->pmon_pass == 1 || c->pmon_pass == 5);
    double x_tor_ins = -1.0, x_q_ins = -1.0, x_occ = -1.0;
    double q_tor_ins = -1.0, q_q_ins = -1.0, q_occ = -1.0;
    double y_tor_ins = -1.0;
    if (cha_ok && ins_pass) {
        sfb_p1_slots_t sl = sfb_p1_slots(group);
        x_tor_ins = cx[sl.tor_ins]; x_q_ins = cx[sl.q_ins]; x_occ = cx[sl.occ];
        q_tor_ins = cq[sl.tor_ins]; q_q_ins = cq[sl.q_ins]; q_occ = cq[sl.occ];
        y_tor_ins = cy[sl.tor_ins];
        double *ins  = c->pmon_pass == 5 ? e->pass5_ins : e->pass1_ins;
        double *base = c->pmon_pass == 5 ? e->base5_ins : e->base_ins;
        ins[rel] = x_tor_ins;
        if (c->rung_gib_s == 0.0)
            base[rel] = x_tor_ins / (window_s > 0 ? window_s : 1.0);
    }
    double denom = e->pass1_ins[rel];      /* CHA X inserts, this (rep,rung) */
    /* PASS 4's DENOMINATOR IS NOT PASS 2's, and that is gate_witness_queue.md
     * §5 item 4 answered.  Pass 2 and 3's numerators are per-queue reject
     * events on the PROBE's queue, so they divide by pass 1 and nothing
     * changes.  Pass 4's -- LLC_LOOKUP.SF_ANY, DIR_LOOKUP, DIR_UPDATE -- are
     * queue-AGNOSTIC: they count every lookup at CHA X, the pressure's
     * included.  Dividing those by pass 1 alone is what made `sf_hit/ins`
     * read 27.78 on `sfb_interC x fwd.home` (host_20260823_2142) against 0.50
     * on the same generator where the queues matched -- a ratio whose
     * numerator and denominator counted different traffic.
     *
     * So on a line with a pass 5 the queue-agnostic ratios divide by BOTH
     * queues' inserts, and when either half is missing they stay EMPTY rather
     * than quietly reverting to the half that is there. */
    double denom_all = denom;
    if (wq >= 0) {
        denom_all = (e->plan_has_pass5 && e->pass1_ins[rel] > 0.0
                     && e->pass5_ins[rel] > 0.0)
                  ? e->pass1_ins[rel] + e->pass5_ins[rel] : -1.0;
    }
    double x_ins_per_s = (x_tor_ins >= 0.0 && window_s > 0.0)
                       ? x_tor_ins / window_s : -1.0;

    /* ---- G14's INSERT HALF (ds §5.3), computed where BOTH terms are real.
     *
     * The ratio is CHA X's PRQ inserts per DEVICE op, and it is what tells the
     * two device `alloc` cells apart: one insert per op is a capacity victim
     * with nothing else happening, two is RdShared + CleanEvict, i.e. the DCOH
     * releasing lines itself.  Getting that backwards would put `victim` on a
     * line whose victims are the DCOH's, and nothing downstream could tell.
     *
     * THE BASELINE IS SUBTRACTED IN BOTH CASES.  On a device probe row port
     * 1's own reads ride the same PRQ, so the rung-0 rate has to come off
     * first; on a host row the PRQ carries the pressure alone and the rung-0
     * rate is ~0, so the same subtraction is a no-op.  One expression, and the
     * widened lower bound (HI_SFB_G14_VICTIM_INS_LO_SHARED) is what pays for
     * the subtraction's noise where it is not a no-op. */
    /* The rung-0 rate in the WITNESS pass's own frame -- the same choice §11
     * makes for G8, and for the same reason: pass 1 and pass 5 count different
     * queues, so crossing them would subtract an IRQ baseline from a PRQ
     * count. */
    const double g14_base = witness_pass == 5 ? e->base5_ins[rel]
                                              : e->base_ins[rel];
    /* THE DEVICE'S OP RATE IN THIS WINDOW.  Its SUBJECT depends on the row and
     * that is not a wart -- it is the same question asked of whichever leg the
     * device is driving:
     *   host probe row + device pressure -> the ARENA leg's rate (port 0)
     *   device probe row                 -> the PROBE's own rate (port 1)
     *
     * THE SECOND CASE WAS MISSING (results index, v2's first implementation
     * gap) and it is a hard prerequisite for Q-D: D1, D2 and D5 are all
     * per-device-op figures -- "is TOR_INSERTS.RRQ[RdCur] about one per device
     * read", "is there an iMC write per device read" -- and with the column
     * empty none of them can be computed at all.  On those rows the device is
     * the probe, so its op count is the walker ring's, over the same shutter
     * window every counter used; probe_bw above already divides exactly that
     * pair, so the two columns cannot disagree. */
    double dev_ops_per_s = -1.0;
    if (dev_press && p0_arm) {
        /* THE PRESSURE LEG WINS WHEREVER IT EXISTS, because G14 divides CHA
         * X's PRQ inserts by it and a row can have BOTH legs live (the device
         * as the probe on port 1 and as the arena pressure on port 0).  Using
         * the probe's rate there would make G14 judge the wrong ratio.
         * The saved pair on a device probe row (see step 6); the live pair
         * everywhere else, where nothing has run the device since. */
        if (p0_win_s > 0.0)                    dev_ops_per_s = p0_win_ops / p0_win_s;
        else if (e->dev->p0_win_s > 0.0)
            dev_ops_per_s = (double)e->dev->p0_ops_win / e->dev->p0_win_s;
    }
    /* ---- G-M1 and G-M2 (mixture-line ds §5.2) ---------------------------
     * Both halves delivered what they were told to, and in the proportion the
     * ladder asked for.  ONE BIT for the two, because they void a cell for
     * one reason: its x coordinate, or its mixture, is not the one designed,
     * so the additive prediction would be evaluated in the wrong place.
     *
     * THE HOST HALF IS JUDGED BY G3 ABOVE, not here: `rung_gib` is the host
     * command on a mixture cell and HI_PAIR_RATE_LO/HI is the same +-5 % band
     * G-M1 asks for, so a second test would be the same test twice.  What is
     * added here is the DEVICE half -- which G3 never sees -- and the ratio. */
    if (mix) {
        mix_bps_dev = dev_ops_per_s > 0.0 ? dev_ops_per_s * (double)HI_LINE
                                          : (p0_arm ? 0.0 : -1.0);
        /* THE RESIDENT LINE'S x IS THE HOST HALF ALONE (ds §3.2).  A resident
         * device makes no host request at all -- its re-reads are DCOH hits --
         * so adding its bytes to the x would move the point by traffic that
         * never reached CHA X, and the three arms would then sit at three
         * different x for the same host command.  press_bytes_per_s_dev still
         * carries the device's own rate, in its own column. */
        if (mix_bps_dev >= 0.0 && !mixres)
            press_bw_csv = press_bw + mix_bps_dev / (double)(1ULL << 30);
        if (mixres) {
            /* ---- G-R3 (ds §5.2): did the host half hold its rate across the
             * arms?  The `host_only` arm of this (rep, rung) is the reference,
             * and the plan's arm order collects it first. */
            if (arm == HI_SFB_ARM_HOST_ONLY) {
                e->mix_host_bps_ref[rel] = mix_bps_host;
            } else {
                int r3 = hi_sfb_gate_mixres_host(mix_bps_host,
                                                 e->mix_host_bps_ref[rel]);
                if (!r3) gate |= HI_SFB_GATE_MIX_HOST;
                if (lf) fprintf(lf, "G-R3 (host rate, arm %s): %.4f GB/s "
                        "against host_only's %.4f -> %s\n",
                        HI_SFB_MIX_ARM_NAMES[arm], mix_bps_host / 1e9,
                        e->mix_host_bps_ref[rel] / 1e9,
                        e->mix_host_bps_ref[rel] > 0.0
                          ? (r3 ? "ok" : "FAIL -- the device half is throttling "
                                  "the host pool, so this arm sits at a "
                                  "different x from the one it is differenced "
                                  "against")
                          : "no reference collected yet, RECORDED");
            }
        } else if (c->rung_gib_s != 0.0) {
            double got_mops = dev_ops_per_s > 0.0 ? dev_ops_per_s / 1e6 : -1.0;
            int m1 = hi_sfb_gate_mix_rate(got_mops, mix_dev_mops);
            double r_ach = -1.0;
            int m2 = hi_sfb_gate_mix_ratio(mix_bps_host,
                                           mix_bps_dev > 0.0 ? mix_bps_dev : 0.0,
                                           cfg->mix_ratio, &r_ach);
            if (!m1 || !m2) gate |= HI_SFB_GATE_MIX_RATE;
            if (lf) fprintf(lf, "G-M1/G-M2: host %.4f GiB/s of %.4f commanded, "
                            "device %.3f Mop/s of %.3f commanded; bytes "
                            "%.3f + %.3f GB/s -> r_achieved %.4f (want %.2f "
                            "+- %.2f) -> %s\n", press_bw, rung_gib, got_mops,
                            mix_dev_mops, mix_bps_host / 1e9,
                            (mix_bps_dev > 0.0 ? mix_bps_dev : 0.0) / 1e9,
                            r_ach, cfg->mix_ratio, HI_SFB_MIX_RATIO_TOL,
                            (m1 && m2) ? "ok"
                            : !m1 ? "FAIL (the device half missed its rate -- "
                                    "the host pool is throttling it, or the "
                                    "other way round)"
                                  : "FAIL (the mixture is not the one "
                                    "commanded)");
        }
    }
    /* ---- G22, RESIDENCY (mixture_pressure ds §5.3) -----------------------
     * The device's own answer to "is this family in your cache", and the only
     * one there is: from the host side a thrashing family and a held family
     * put the same N_dev lines in the same snoop-filter set, which is how the
     * 2026-08-25 runs passed five host-side gates on an arena the device
     * never held (device_cached_not_tracked §12).
     *
     * JUDGED ONLY UNDER serialize, AND ONLY ON THE PIN CONSTRUCTION.  Under
     * TGEN_MODE_PRESSURE the rate is the rung's cap and says nothing about
     * latency (ds §3.3); off the pin construction there are cells -- the
     * `cleanevict` control's 8192 lines -- that are MEANT not to fit, and a
     * gate that fired on them would be noise.  Everywhere else the number is
     * still written to the log, unjudged. */
    if (dev_press && p0_arm && dev_ops_per_s > 0.0) {
        /* THE DENOMINATOR IS THE TIME THE DEVICE WAS ISSUING, NOT THE WINDOW,
         * and only under `serialize` are the two ever different.  The leg has
         * a finite TIMES and the probe holds the window open for
         * window_s + HI_WALK_SLACK_S = 6 s, so an engine that reaches
         * TASK_SUCCESS early spends the rest of it idle -- and a wall-window
         * average over that is not a latency at all.
         *
         * MEASURED, log/ldir_sf_busy/mixture_20260826_0319, the run that
         * caught this: 14.95 M ops / 6.000 s = 401 ns/op against the SAME
         * cell's warm-up at 1.82 M ops / 0.300 s = 164 ns/op.  401 lands in
         * ds §5.3's "third state" band, where the spec says do NOT widen the
         * gate -- and it was right: the fix is the denominator, not the
         * threshold, which is unchanged at 300 ns.
         *
         * ONLY WHEN THE LEG ACTUALLY RAN OUT.  A device that goes quiet
         * mid-window WITHOUT reaching TASK_SUCCESS is stalled, and the gap is
         * then the measurement -- excluding it would forgive exactly the
         * failure the gate exists to catch. */
        double t_op_ns_local = 1e9 / dev_ops_per_s;
        double ops_rate      = dev_ops_per_s;
        int    ran_out  = e->dev->arena_serialize && e->dev->arena_ran_out
                          && e->dev->p0_busy_s > 0.0 && e->dev->p0_ops_win > 0;
        if (ran_out) {
            ops_rate      = (double)e->dev->p0_ops_win / e->dev->p0_busy_s;
            t_op_ns_local = 1e9 / ops_rate;
        }
        int judged = cfg->pin_ways > 0 && e->dev->arena_serialize;
        int ok     = hi_sfb_gate_resident(ops_rate);
        if (judged && !ok) gate |= HI_SFB_GATE_RESIDENT;
        /* ---- G-R1 / G-R2, THE ARMS' SELF-WITNESSES (mixture-resident ds
         * §5.2).  Same reading, opposite expectations, and each arm is only
         * judged where its own claim has to hold:
         *
         *   RESIDENT at rung 0 -- the host pool is parked, so nothing is
         *     taking the device's lines and t_op MUST be the hit time.  At a
         *     loaded rung it must NOT be: that is the measurement.
         *   NONRES anywhere -- its family is over W per bucket by
         *     construction, so it thrashes at every rung, rung 0 included.
         *
         * G-R1 IS RUNG-0 ONLY, and that is the whole difference from G22.
         * G22 asks "is this family resident" of a construction where the
         * answer must be yes throughout; here losing residency under load is
         * the result, so a gate that fired on it would throw away every cell
         * that measured something. */
        if (mixres) {
            t_op_ns = t_op_ns_local;
            if (arm == HI_SFB_ARM_RESIDENT && c->rung_gib_s == 0.0) {
                if (!ok) gate |= HI_SFB_GATE_RESIDENT;
                if (lf) fprintf(lf, "G-R1 (resident, rung 0): %.0f ns/op "
                        "against the %.0f ns hit bound -> %s\n", t_op_ns,
                        HI_SFB_G22_T_OP_NS, ok ? "ok"
                        : "FAIL -- the family is not resident with NOTHING "
                          "taking its lines, so no arm of this rung measures "
                          "a back-invalidation");
            } else if (arm == HI_SFB_ARM_NONRES) {
                int r2 = t_op_ns >= HI_SFB_MIXRES_THRASH_NS;
                if (!r2) gate |= HI_SFB_GATE_RESIDENT;
                if (lf) fprintf(lf, "G-R2 (nonres): %.0f ns/op against the "
                        "%.0f ns thrash floor -> %s\n", t_op_ns,
                        HI_SFB_MIXRES_THRASH_NS, r2 ? "ok"
                        : "FAIL -- the negative control is not thrashing, so "
                          "it is not a control");
            }
            /* dev_miss_frac is the RESIDENT arm's quantity: it interpolates
             * between t_hit and t_cold, which is exact for a family that fits
             * (it never pays t_thrash, having no self-eviction to do) and
             * meaningless for one that does not.  Written unjudged on nonres
             * so the column is never silently a different quantity. */
            if (arm == HI_SFB_ARM_RESIDENT
                && hi_sfb_miss_frac(t_op_ns, cfg->t_hit_ns, cfg->t_cold_ns,
                                    &dev_miss_frac) == 0) {
                /* ---- G-R4: WAS THE DEVICE STILL ISSUING WHEN THE SHUTTER
                 * CLOSED?  t_op is a per-op property and survives an early
                 * finish; a RATE does not.  The device's ops are divided by
                 * the time it was busy while SF_EVICTION is divided by the
                 * shutter, so the two only compose if the busy stretch
                 * CONTAINS the shutter.  When it does not, the rate columns
                 * go out EMPTY and dev_miss_frac stays -- it is still true. */
                double busy = e->dev->arena_serialize && e->dev->p0_busy_s > 0.0
                            ? e->dev->p0_busy_s : window_s;
                if (busy >= window_s + HI_SFB_MIXRES_BUSY_MARGIN_S) {
                    dev_miss_per_s = dev_miss_frac * ops_rate;
                } else {
                    if (lf) fprintf(lf, "G-R4 (busy window): the device issued "
                            "for %.3f s against a %.3f s shutter (+%.1f s "
                            "margin) -- dev_miss_per_s and f_dev_lb stay "
                            "EMPTY, dev_miss_frac stands\n", busy, window_s,
                            HI_SFB_MIXRES_BUSY_MARGIN_S);
                }
            }
        }
        if (lf) fprintf(lf, "G22 (residency): device %.3f Mop/s busy = %.0f "
                        "ns/op against the %.0f ns hit bound -> %s "
                        "(%llu ops, busy %.3f s of a %.3f s window, ran_out=%d; "
                        "dev_ops_per_s column reads %.3f Mop/s)\n",
                        ops_rate / 1e6, t_op_ns_local, HI_SFB_G22_T_OP_NS,
                        !judged ? "RECORDED, not judged (needs --pin-ways with "
                                  "--arena-mode serialize)"
                                : ok ? "ok" : "FAIL -- the family is NOT resident, "
                                  "so nothing this cell measured is about a "
                                  "device-HELD line",
                        (unsigned long long)e->dev->p0_ops_win,
                        e->dev->p0_busy_s, e->dev->p0_win_s,
                        e->dev->arena_ran_out, dev_ops_per_s / 1e6);
    }
    /* ---- WHY A DEVICE PROBE ROW STILL LEAVES THIS COLUMN EMPTY ------------
     * The results index calls the gap "v2's first implementation gap" and ds
     * §11 item 11 makes filling it a hard prerequisite for Q-D, because D1, D2
     * and D5 are all per-device-op figures.  Filling it FROM THE DEVICE was
     * tried on 2026-08-25 and is wrong, measured:
     *
     *   `e->dev->p1_ops` is `res.p1.req_counter`, the hardware's CUMULATIVE
     *   request counter for the whole device phase -- warm-up, window, and the
     *   tail after the shutter closes.  hi_dev.h already says this in as many
     *   words for the port-0 twin ("The cumulative counter cannot serve -- it
     *   includes the warm-up, where the rate is not the rate under test"),
     *   which is why `p0_ops_win` / `p0_win_s` exist.  There is no port-1
     *   equivalent.
     *
     *   MEASURED, log/ldir_sf_busy/census_C_20260825_1910/C4_req, the
     *   `interCD_nc x alloc.host` cells at rung 2.5 `same`: p1_ops / window_s
     *   reported 1.089 Mop/s at EVERY cell, while the CHA's own in-window
     *   count of the same requests (TOR_INSERTS.PRQ_NON_IOSF at X') read
     *   1.163 Mop/s at rung 0 and 0.134 Mop/s at rung 2.5 -- the device really
     *   had slowed 8.7x, exactly as its own p50 (435 -> 4045 ns) says, and the
     *   cumulative ratio hid all of it.  A wrong number in a frozen schema-5
     *   column is worse than an empty one, so the column stays empty.
     *
     * THE DENOMINATOR Q-D ACTUALLY WANTS IS `TOR_INSERTS.RRQ` (pass 14 slot 1,
     * and counter 3 of every opcode pass).  It is the count of device requests
     * that reached the home CHA INSIDE the shutter window, taken by the same
     * instrument in the same window as the residency it normalises -- so it
     * removes a cross-instrument assumption instead of adding one, and the
     * opcode passes' `RdCur / NOFILT` ratio needs no device rate at all.
     * ds §10 item 35's self-check is restated on that basis in §12.8. */
    (void)0;
    if (dev_press && p0_arm && ins_pass && c->pmon_pass == witness_pass
        && same && c->rung_gib_s != 0.0
        && x_ins_per_s >= 0.0 && dev_ops_per_s > 0.0) {
        double press_ins = x_ins_per_s - (g14_base > 0.0 ? g14_base : 0.0);
        if (press_ins < 0.0) press_ins = 0.0;
        e->dev_ins_per_op[rel] = press_ins / dev_ops_per_s;
        /* ---- G-M4 IS RECORDED, NOT JUDGED, ON A MIXTURE LINE ------------
         * (mixture-line ds §5.2 G-M4, §10 item 5.)  The device half's PRQ
         * inserts at CHA X are the witness this ratio is built from, and on
         * THIS construction -- port 0 under TGEN_MODE_PRESSURE -- that
         * counter reads a flat 0 while `dev_ops_per_s` is exactly the
         * commanded rate (mixture_pressure §5's zero-PRQ anomaly, still
         * unresolved).  ds §10 item 5 says so in advance and names the
         * fallback: the device half is read from SF_EVICTION's shape (E-M3)
         * and from its own op rate, not from a CHA-side insert count.
         *
         * SO THE RATIO IS STILL COMPUTED AND STILL WRITTEN -- the zero IS the
         * datum -- but it does not set a gate bit, for the same reason
         * `assoc` does not: a bit here would void every cell of the line for
         * a blindness the design doc already recorded as a blind spot. */
        if (!mix
            && !hi_sfb_gate_dev_self((hi_sfb_release_t)cfg->dev_release,
                                     cfg->sfb_dev,
                                     press_ins, HI_SFB_G14_EVICT_UNKNOWN,
                                     dev_ops_per_s))
            gate |= HI_SFB_GATE_PRESS_SELF;
        if (lf) fprintf(lf, "G14 (insert half): CHA X %s inserts %.3f M/s "
                        "(baseline %.3f M/s), device %.3f Mop/s -> %.3f "
                        "inserts/op; claimed release %s -> %s\n",
                        SFB_Q_NAMES[sfb_queue(cfg) == SFB_Q_PRQ
                                    ? SFB_Q_PRQ : (wq >= 0 ? wq : SFB_Q_PRQ)],
                        x_ins_per_s / 1e6, (g14_base > 0.0 ? g14_base : 0.0) / 1e6,
                        dev_ops_per_s / 1e6, e->dev_ins_per_op[rel],
                        HI_SFB_RELEASE_NAMES[cfg->dev_release],
                        mix ? "RECORDED, not judged -- G-M4 on a mixture line "
                              "(ds §10 item 5: PRQ is blind to port 0 under "
                              "TGEN_MODE_PRESSURE; read the device half from "
                              "SF_EVICTION and dev_ops_per_s instead)"
                        : cfg->dev_release == HI_SFB_REL_BY_ASSOC
                          ? "RECORDED, not judged (dcoh_set_assoc ds §5.3)"
                        : (gate & HI_SFB_GATE_PRESS_SELF) ? "FAIL" : "ok");
    }

    /* ---- 11. the gates (ds §5.3) ---------------------------------------- */
    if (buf_full || samples < (uint64_t)cfg->min_samples)
        gate |= HI_GATE_FEW_SAMPLES;
    /* G2 asks whether the holders kept ahead of the probe.  With no holder
     * pool (F2) there is nobody who could be late, and judging it would set
     * the bit on every cell of a line whose whole point is their absence. */
    if (!cfg->holder_none && late_blocks > 0)
        gate |= HI_GATE_HOLDER_LATE;                           /* G2 */
    if (cfg->sfb_dev) {
        /* G1, THE DEVICE FORM (device_bw_lat_probe's corrected G6, 2026-08-20):
         * the holder's own RFO is 1 CAS per swept line by construction, so a
         * forward-served cell reads ~1 CAS per swept line plus ambient and a
         * DRAM-served one (copy written back, then read again) ~2.  Judged
         * ONLY at rung 0 on an LS-home `nc` row, where that control was
         * measured; everywhere else the ratio is RECORDED and not judged. */
        if (c->rung_gib_s == 0.0 && cfg->home_sock == 1
            && cfg->dev_hint == TGEN_HINT_RD_NC) {
            uint64_t swept = kh1.covered_lines - kh0.covered_lines;
            int imc_ok_g1 = imc_ok0 && imc_ok1 && swept > 0;
            double per_swept = imc_ok_g1
                ? (double)(imc1.cas_read - imc0.cas_read) / (double)swept : -1.0;
            if (!imc_ok_g1 || per_swept >= HI_SFB_DEV_CAS_PER_SWEPT_MAX)
                gate |= HI_GATE_NO_FORWARD;                    /* G1 (dev) */
            if (lf) fprintf(lf, "G1 (device form): imc_cas_rd per swept line %.3f "
                            "(gate >= %.1f; n/a if imc unavailable)\n",
                            per_swept, HI_SFB_DEV_CAS_PER_SWEPT_MAX);
        }
        if (!e->walk_shadow_ok || e->dev->walk_acc_ok == 0)
            gate |= HI_SFB_GATE_WALK;                          /* G12 */
        if (e->dev->ran_out) gate |= HI_GATE_FEW_SAMPLES;
    } else if (cfg->vcore_set != BW_VCORE_SET_OFFCORE
               && (!vc_net_ok || fwd_hop < HI_FWD_PER_HOP_MIN))
        gate |= HI_GATE_NO_FORWARD;                            /* G1 */
    if (db.p50 > 0.0
        && fabs(da.p50 - db.p50) > fmax(HI_RECOVERY_ABS_NS,
                                        HI_RECOVERY_REL * db.p50))
        gate |= HI_GATE_NO_RECOVERY;
    if (rung_gib > 0.0) {                                      /* G3 */
        if (press_bw > HI_PAIR_RATE_HI * rung_gib)
            gate |= HI_GATE_PAIR_RATE;
        else if (press_bw < HI_PAIR_RATE_LO * rung_gib)
            gate |= HI_GATE_SATURATED;   /* a ceiling is a ladder endpoint */
    }
    if (dev_press && p0_arm && !e->dev->walk_p0_cnt_ok) gate |= HI_SFB_GATE_WALK;   /* G12, port 0 */
    /* G15 (ds §5.3): `fwd.dev`'s pressure holder fell behind port 0, so some
     * of the device's reads found the arena clean and made the snoop filter
     * forward nothing.  Same criterion, same per-block judging and the same
     * void-the-cell-not-the-run rule as G2. */
    if (have_phold && e->dev->press_late_blocks > 0)
        gate |= HI_SFB_GATE_PRESS_HOLDER;
    if (pair_torn > 0) gate |= HI_GATE_PAIR_TORN;
    if (e->purity_min >= 0.0 && e->purity_min < HI_SFB_PURITY_MIN)
        gate |= HI_SFB_GATE_PURITY;                            /* G7 */
    if (!plat_samples_armed() || plat_samples_dropped() > 0)
        gate |= HI_SFB_GATE_SAMPLES;                           /* G13 */
    /* G8 AND G10 BOTH NEED THE RUNG-0 BASELINE, and neither may be judged
     * without one.  The baseline is CHA X's insert rate with the pressure
     * parked -- the probe's and the holder's own share -- and it is published
     * by the pass-1 rung-0 cell of this same cha_rel.  A ladder that does not
     * start at rung 0 has no baseline, and judging against a zero would fail
     * every cell for a reason that is the ladder's, not the machine's.  So the
     * gates are SKIPPED and the raw log says why. */
    /* G10 needs nothing carried between cells: X and Y are both measured HERE
     * (see hi_sfb.h).  G8's upper bound still uses the rung-0 baseline, which
     * is safe for an upper bound and skipped when the ladder has no rung 0. */
    /* THE BASELINE MUST BE IN THE WITNESS PASS'S OWN FRAME.  G8's X-quiet term
     * compares CHA X's rate against its rung-0 rate; when the witness is pass
     * 5 that rung-0 rate is pass 5's, not pass 1's.  Crossing the two would
     * compare an IRQ count against an RRQ baseline -- the same category error
     * the fifth pass exists to remove. */
    /* ON A MIXTURE CELL THE BASELINE IS THE PASS'S OWN, not the witness
     * pass's: G8's X-quiet term compares CHA X's rate against its rung-0
     * rate, and pass 1 and pass 5 count different queues.  Both are judged
     * here (see judge_conc below), so each has to take its own frame -- the
     * same category error the fifth pass exists to remove, one level down. */
    const double base_here = mix
                           ? (c->pmon_pass == 5 ? e->base5_ins[rel]
                                                : e->base_ins[rel])
                           : (witness_pass == 5 ? e->base5_ins[rel]
                                                : e->base_ins[rel]);
    int have_base = base_here > 0.0;
    double y_ins_per_s = (y_tor_ins >= 0.0 && window_s > 0.0)
                       ? y_tor_ins / window_s : -1.0;
    if (wq >= 0 && !e->plan_has_pass5 && c->pmon_pass == 1
        && c->rung_gib_s != 0.0 && lf)
        fprintf(lf, "G8/G10: NOT JUDGED -- this line's pressure arrives on the "
                "%s queue and pass 1 counts the PROBE's (%s), so neither gate "
                "can witness it.  The plan has no pass 5 to ask instead "
                "(doc/opened_issues/ldir_sf_busy/gate_witness_queue.md)\n",
                SFB_Q_NAMES[wq], SFB_Q_NAMES[sfb_queue(cfg)]);
    /* ---- WHICH PASSES JUDGE G8 / G10, AND AGAINST WHAT ------------------
     * Off a mixture line there is ONE generator, it lands on ONE queue, and
     * the witness pass is the pass that counts that queue.
     *
     * A MIXTURE HAS TWO, ON TWO QUEUES, so one pass cannot witness both: pass
     * 1 counts the probe's IRQ, where the cold-read pool is and the device is
     * invisible, and pass 5 counts PRQ, where the reverse holds.  Judging
     * only the witness pass would ask PRQ alone to carry 0.8 of the WHOLE
     * mixture's line rate and fail every cell at r = 0.5; judging both, each
     * against its own generator's rate, asks each queue exactly the question
     * G10 exists for -- did THIS pressure land on CHA X.  (mixture-line ds
     * §5.1: pass 1 counts the probe's IRQ, pass 5 the device's PRQ.) */
    int judge_conc = (c->pmon_pass == witness_pass);
    double pool_per_s = press_bw * (double)(1ULL << 30) / (double)HI_LINE;
    if (mix) {
        /* PASS 1 IS THE MIXTURE'S ONLY JUDGED WITNESS, and pass 5 is not
         * silenced but BLIND.  Pass 1 counts CHA X's IRQ, where the 16-core
         * cold-read pool arrives, and G10's question -- did this pressure
         * land on CHA X and not somewhere else -- is answerable there against
         * the pool's own line rate.  Pass 5 counts PRQ, and on this
         * construction (port 0, TGEN_MODE_PRESSURE) PRQ reads a flat 0 while
         * the device delivers exactly its commanded rate: mixture_pressure
         * §5's zero-PRQ anomaly, written down in advance as ds §10 item 5.
         * Judging G10 there would void every cell of the line for a counter
         * that cannot see the traffic, so the pass RECORDS instead -- and the
         * zero it records is what makes the blind spot visible in `data/`. */
        judge_conc = (c->pmon_pass == 1);
        if (c->pmon_pass == 5 && lf)
            fprintf(lf, "G8/G10: NOT JUDGED on pass 5 of a mixture line -- it "
                    "counts PRQ, and port 0 (%s) puts no insert there (device "
                    "%.3f Mop/s, CHA X PRQ %.3f M/s).  The device half is read "
                    "from SF_EVICTION's shape and its own rate instead (ds §10 "
                    "item 5)\n",
                    e->dev && e->dev->arena_serialize ? "TGEN_MODE_SERIALIZE"
                                                      : "TGEN_MODE_PRESSURE",
                    dev_ops_per_s > 0.0 ? dev_ops_per_s / 1e6 : -1.0,
                    x_ins_per_s >= 0.0 ? x_ins_per_s / 1e6 : -1.0);
        /* A pass whose own generator delivered nothing has no lower bound to
         * be judged against -- that failure is G-M1's, and it has already
         * fired. */
        if (pool_per_s <= 0.0) judge_conc = 0;
    }
    if (judge_conc && x_ins_per_s >= 0.0 && y_ins_per_s >= 0.0
        && c->rung_gib_s != 0.0) {
        /* `assoc` KEEPS ONLY THE HALF THAT IS NOT ITS OWN RESULT, for exactly
         * G14's reason (hi_sfb.h): G10's lower bound says CHA X saw ~one
         * insert per device op, and whether it did IS what dcoh_set_assoc
         * measures -- a family the DCOH holds makes no host request at all.
         * Judging it would set the gate bit on every cell that answers the
         * question.  The elsewhere-is-quiet half, and `diff`'s X-quiet half,
         * are untouched by the DCOH's hit rate and stay gates. */
        int assoc = cfg->release == HI_SFB_REL_BY_ASSOC;
        if (same) {                                            /* G10 */
            int ok = assoc ? hi_sfb_gate_conc_quiet(y_ins_per_s, pool_per_s)
                           : hi_sfb_gate_conc(x_ins_per_s, y_ins_per_s,
                                              pool_per_s);
            if (!ok) gate |= HI_SFB_GATE_CONC;
            if (assoc && lf)
                fprintf(lf, "G10 (assoc): X %.3f M/s per %.3f Mop/s = %.3f "
                        "inserts/op RECORDED, not judged; control slice %.3f "
                        "M/s -> %s\n", x_ins_per_s / 1e6, pool_per_s / 1e6,
                        pool_per_s > 0.0 ? x_ins_per_s / pool_per_s : -1.0,
                        y_ins_per_s / 1e6, ok ? "ok" : "FAIL");
        } else if (have_base) {                                /* G8  */
            int ok = assoc
                   ? hi_sfb_gate_diff_xquiet(x_ins_per_s, base_here)
                   : hi_sfb_gate_diff(x_ins_per_s, y_ins_per_s,
                                      base_here, pool_per_s);
            if (!ok) gate |= HI_SFB_GATE_DIFF;
        }
    }
    double sf_evict_per_s = -1.0, sf_hit_per_ins = -1.0;
    double dir_lookup_per_ins = -1.0, dir_update_per_ins = -1.0;
    double f_dev = -1.0;                          /* schema 6 (ds §14.2)     */
    if (cha_ok && c->pmon_pass == 4) {
        sf_evict_per_s = window_s > 0.0 ? cx[0] / window_s : -1.0;
        if (c->rung_gib_s == 0.0 && sf_evict_per_s >= 0.0)
            e->base_sf_evict[rel] = sf_evict_per_s;      /* G-F1a's ambient */
        if (denom_all > 0.0) {          /* BOTH queues -- see denom_all above */
            sf_hit_per_ins     = cx[1] / denom_all;
            dir_lookup_per_ins = cx[2] / denom_all;
            dir_update_per_ins = cx[3] / denom_all;
        }
        /* ---- f_dev_lb, THE DEVICE'S SHARE OF THE VICTIMS (mixture-resident
         * ds §5.4).  A pass-4 quantity: SF_EVICTION is what the host pool's
         * own victims cost, and the device's rate comes from its miss
         * fraction -- two readings taken in the SAME cell, which is why this
         * sits here and not in the reader.
         *
         * A LOWER BOUND IN BOTH TERMS.  The numerator misses any device line
         * taken but not yet walked back to, and the denominator has been
         * MEASURED not to contain the device's share (mixture_pressure:
         * rung 10 == rung 0 while the device lost 1.84 M lines/s).  Both err
         * downward, which is the direction a bound may err. */
        if (mixres && dev_miss_per_s >= 0.0 && sf_evict_per_s >= 0.0) {
            if (hi_sfb_f_dev_lb(dev_miss_per_s, sf_evict_per_s, &f_dev_lb) != 0)
                f_dev_lb = -1.0;
            if (lf) fprintf(lf, "f_dev_lb (arm %s): device %.4g miss/s vs "
                    "SF_EVICTION %.4g/s -> %s\n", HI_SFB_MIX_ARM_NAMES[arm],
                    dev_miss_per_s, sf_evict_per_s,
                    f_dev_lb >= 0.0 ? "see column" : "EMPTY (no victims at all "
                    "this cell -- a 0 would claim the filter chose and never "
                    "chose the device)");
        }
        if (same && c->rung_gib_s != 0.0) {
            /* G9 for every pressure but a device `alloc`, whose verdict needs
             * numbers this function is not given -- v1 returned an
             * unconditional 1 there, so a device line could reach a figure
             * with nothing proving the snoop filter did anything. */
            if (!(dev_press && cfg->press_sf == HI_SFB_SF_ALLOC)) {
                /* dev_press covers `mix` too, so a mixture cell takes the
                 * device branch below and never reaches G9's host form. */
                /* G9, release-aware.  On a `flush` line the old form is not
                 * merely uninformative but BACKWARDS -- it passes exactly the
                 * runs whose flush failed to release (ablation ds §4,
                 * G-F1a). */
                if (!hi_sfb_gate_self_rel(cfg->press_sf, cfg->press_own,
                                          cfg->press_site, cfg->release,
                                          sf_evict_per_s, sf_hit_per_ins,
                                          dir_update_per_ins,
                                          e->base_sf_evict[rel]))
                    gate |= HI_SFB_GATE_PRESS_SELF;         /* G9 / G-F1a */
                if (lf && cfg->release == HI_SFB_REL_BY_FLUSH)
                    fprintf(lf, "G-F1a (flush): SF_EVICTION %.4g/s against "
                            "rung-0 ambient %.4g/s (gate <= %.1f x) -> %s\n",
                            sf_evict_per_s, e->base_sf_evict[rel],
                            HI_SFB_FLUSH_EVICT_AMBIENT_X,
                            (e->base_sf_evict[rel] > 0.0
                             && sf_evict_per_s <= HI_SFB_FLUSH_EVICT_AMBIENT_X
                                                  * e->base_sf_evict[rel])
                            ? "ok" : "FAIL");
            } else if (cfg->release == HI_SFB_REL_BY_PINFIT) {
                /* G16 (ds §14.6), THE TWIN CONTROL, and it is a gate on the
                 * CONSTRUCTION rather than on a mechanism.  `pinfit` puts
                 * P + N_dev <= 25 lines in every set, so nothing is ever
                 * evicted and the device's re-reads all hit inside the DCOH:
                 * CHA X should see almost no port-0 inserts.  If it does, then
                 * either the pin pool is not holding P ways or N* < N_dev --
                 * and in both cases the VICTIM line of the same run has
                 * victims that are not all the device's, which is why ds §14.6
                 * forbids writing a bare `victim` there too. */
                if (!hi_sfb_gate_pinfit(e->dev_ins_per_op[rel], cfg->sfb_dev))
                    gate |= HI_SFB_GATE_PRESS_SELF;             /* G16 */
                if (lf) fprintf(lf, "G16 (pinfit): PRQ inserts/op %.4f against "
                                "a bound of %.2f -> %s.  This is the gate on "
                                "the PIN POOL: a failure here says the ways "
                                "are not held, so the twin `victim` line's "
                                "victims are not all the device's either\n",
                                e->dev_ins_per_op[rel],
                                cfg->sfb_dev ? HI_SFB_G16_INS_MAX_SHARED
                                             : HI_SFB_G16_INS_MAX,
                                (gate & HI_SFB_GATE_PRESS_SELF) ? "FAIL" : "ok");
            } else if (e->dev_ins_per_op[rel] >= 0.0 && dev_ops_per_s > 0.0) {
                /* G14's SECOND HALF.  The insert ratio came out of the witness
                 * cell of this same (rep, rung) and is passed back as a rate
                 * against THIS cell's device op rate, which reproduces the
                 * stored ratio exactly -- both of its terms were measured in
                 * one window, and only the eviction rate is this cell's. */
                if (!mix
                    && !hi_sfb_gate_dev_self((hi_sfb_release_t)cfg->dev_release,
                                             cfg->sfb_dev,
                                             e->dev_ins_per_op[rel] * dev_ops_per_s,
                                             sf_evict_per_s, dev_ops_per_s))
                    gate |= HI_SFB_GATE_PRESS_SELF;         /* G14 */
                if (lf) fprintf(lf, "G14 (eviction half): SF_EVICTION %.3f M/s "
                                "over %.3f Mop/s = %.3f per op; inserts/op "
                                "%.3f -> %s\n", sf_evict_per_s / 1e6,
                                dev_ops_per_s / 1e6,
                                sf_evict_per_s / dev_ops_per_s,
                                e->dev_ins_per_op[rel],
                                cfg->dev_release == HI_SFB_REL_BY_ASSOC
                                  ? "RECORDED, not judged"
                                : (gate & HI_SFB_GATE_PRESS_SELF) ? "FAIL" : "ok");
            } else if (lf) {
                fprintf(lf, "G14: NOT JUDGED -- the witness pass did not run "
                        "at this rung, so there is no insert-per-op ratio to "
                        "combine with SF_EVICTION\n");
            }
            /* ---- f_dev (ds §14.2), a COLUMN and not a gate ---------------
             * The share of this cell's snoop-filter victims that were the
             * DEVICE'S: its PRQ insert rate over the SF_EVICTION rate.  The
             * device has to re-fetch every line it loses, so one PRQ insert
             * stands for one earlier device victim -- PROVIDED the DCOH is not
             * releasing lines on its own, which is what the `pinfit` twin
             * (G16) is there to rule out.  It is INFERRED, not counted; ds
             * §14.11 item 19 keeps that in the blind spots, and a direct CLST
             * H2D witness is the thing that would replace it.
             *
             * Both terms come from the SAME (rep, rung, rel): the numerator is
             * the witness pass's stored ratio times this cell's device rate,
             * the denominator is this cell's own SF_EVICTION. */
            if (cfg->pin_ways > 0 && e->dev_ins_per_op[rel] >= 0.0
                && dev_ops_per_s > 0.0 && sf_evict_per_s > 0.0) {
                f_dev = e->dev_ins_per_op[rel] * dev_ops_per_s / sf_evict_per_s;
                if (lf) fprintf(lf, "f_dev = %.3f (dev ins %.3f M/s / "
                                "SF_EVICTION %.3f M/s)\n", f_dev,
                                e->dev_ins_per_op[rel] * dev_ops_per_s / 1e6,
                                sf_evict_per_s / 1e6);
            }
        }
    }

    /* ---- 12. the row (schema 5, hi_sfb.h) -------------------------------- *
     * Every column this pass did not measure is EMPTY.  A cell programs ONE
     * group, so at most one pass's four counters are real in any row and the
     * other three passes' columns are blank -- a measured 0 there would claim
     * the counter fired zero times, which is a different statement from "this
     * row did not program that counter". */
    char b_stall[32], b_fwd[32], b_ff[32], b_fn[32], b_fd[32];
    char b_vce[4][24], b_s0[4][32], b_s1[4][32];
    char b_imc_rd[32], b_imc_wr[32], b_cas_op[32], b_cas_sw[32];
    char b_xins[32], b_xrej[32], b_xocc[32];
    char b_qins[32], b_qrej[32], b_qocc[32], b_yins[32];
    char b_r2[4][32], b_r3[4][32], b_p4[4][32];
    char b_pbw[32], b_rel[24], b_k[24];
    int  imc_ok = imc_ok0 && imc_ok1;

    if (pair_stall >= 0.0) snprintf(b_stall, sizeof b_stall, "%.4f", pair_stall);
    else                   b_stall[0] = '\0';
    if (fwd_hop >= 0.0) {
        snprintf(b_fwd, sizeof b_fwd, "%.4f", fwd_hop);
        snprintf(b_ff,  sizeof b_ff,  "%.4f", fr_fwd);
        snprintf(b_fn,  sizeof b_fn,  "%.4f", fr_none);
        snprintf(b_fd,  sizeof b_fd,  "%.4f", fr_dram);
    } else { b_fwd[0] = b_ff[0] = b_fn[0] = b_fd[0] = '\0'; }
    for (int k = 0; k < 4; k++) {
        if (vc_net_ok) snprintf(b_vce[k], sizeof b_vce[k], "%" PRIu64, vce[k]);
        else           b_vce[k][0] = '\0';
        if (cha_ok) {
            snprintf(b_s0[k], sizeof b_s0[k], "%.0f", s0e[k]);
            snprintf(b_s1[k], sizeof b_s1[k], "%.0f", s1e[k]);
        } else { b_s0[k][0] = b_s1[k][0] = '\0'; }
    }
    if (imc_ok) {
        uint64_t rd = imc1.cas_read - imc0.cas_read;
        uint64_t wr = imc1.cas_write - imc0.cas_write;
        snprintf(b_imc_rd, sizeof b_imc_rd, "%.6f",
                 (double)rd * (double)HI_LINE / (double)(1ULL << 30));
        snprintf(b_imc_wr, sizeof b_imc_wr, "%.6f",
                 (double)wr * (double)HI_LINE / (double)(1ULL << 30));
        double probe_lines = cfg->sfb_dev ? (double)e->dev->p1_ops
                                          : (double)samples * (double)cfg->hops;
        if (probe_lines > 0.0)
            snprintf(b_cas_op, sizeof b_cas_op, "%.4f", (double)rd / probe_lines);
        else b_cas_op[0] = '\0';
        uint64_t swept = kh1.covered_lines - kh0.covered_lines;
        if (swept > 0) snprintf(b_cas_sw, sizeof b_cas_sw, "%.4f",
                                (double)rd / (double)swept);
        else b_cas_sw[0] = '\0';
    } else {
        b_imc_rd[0] = b_imc_wr[0] = b_cas_op[0] = b_cas_sw[0] = '\0';
    }
    /* pass 1's three ratios, for X, X' and Y.
     *
     * A RATIO WITH NO DENOMINATOR IS EMPTY, NOT 0 -- the file's own rule, and
     * until 2026-08-26 these three broke it.  A queue that took ZERO requests
     * in the window has no rejects-per-insert and no occupancy-per-insert:
     * "measured, and it was zero" is a different claim from "there was
     * nothing to divide by", and only the first is true of a busy CHA whose
     * PRQ happens to be idle.
     *
     * MEASURED, mixture-line pass 5 (this run): the device delivers 41.9
     * Mop/s while CHA X's PRQ reads 0 inserts, and a 0.000 in these columns
     * was then pooled by extract_sfb.py with pass 1's 255.8 -- the frozen
     * summary carried 127.9, half of a number that was never measured.  The
     * INSERT RATE stays 0: that one IS a measurement, and it is the record of
     * the zero-PRQ anomaly. */
    if (x_ins_per_s >= 0.0) {
        snprintf(b_xins, sizeof b_xins, "%.1f", x_ins_per_s);
        if (x_q_ins > 0.0)
            snprintf(b_xrej, sizeof b_xrej, "%.6f",
                     cx[sfb_p1_slots(group).rej] / x_q_ins);
        else b_xrej[0] = '\0';
        if (x_tor_ins > 0.0)
            snprintf(b_xocc, sizeof b_xocc, "%.3f", x_occ / x_tor_ins);
        else b_xocc[0] = '\0';
    } else { b_xins[0] = b_xrej[0] = b_xocc[0] = '\0'; }
    /* X' is reported ONLY on a cross-socket row whose pass-1 group is the
     * REQUESTER-side flavour: on a same-socket row X' IS X (ds §7 says those
     * columns are non-empty on the cross-socket rows only), and on the home
     * side of a cross-socket row the group counts the wrong queue for the
     * requester's box. */
    if (q_tor_ins >= 0.0 && cfg->home_sock != cfg->req_sock && cfg->req_side
        && window_s > 0.0) {
        snprintf(b_qins, sizeof b_qins, "%.1f", q_tor_ins / window_s);
        if (q_q_ins > 0.0)                          /* same rule as X above */
            snprintf(b_qrej, sizeof b_qrej, "%.6f",
                     cq[sfb_p1_slots(group).rej] / q_q_ins);
        else b_qrej[0] = '\0';
        if (q_tor_ins > 0.0)
            snprintf(b_qocc, sizeof b_qocc, "%.3f", q_occ / q_tor_ins);
        else b_qocc[0] = '\0';
    } else { b_qins[0] = b_qrej[0] = b_qocc[0] = '\0'; }
    if (y_tor_ins >= 0.0 && window_s > 0.0)
        snprintf(b_yins, sizeof b_yins, "%.1f", y_tor_ins / window_s);
    else b_yins[0] = '\0';

    for (int k = 0; k < 4; k++) {
        b_r2[k][0] = b_r3[k][0] = b_p4[k][0] = '\0';
        if (!cha_ok || denom <= 0.0) continue;
        if (c->pmon_pass == 2) snprintf(b_r2[k], sizeof b_r2[k], "%.6f", cx[k] / denom);
        if (c->pmon_pass == 3) snprintf(b_r3[k], sizeof b_r3[k], "%.6f", cx[k] / denom);
    }
    if (c->pmon_pass == 4) {
        if (sf_evict_per_s >= 0.0)
            snprintf(b_p4[0], sizeof b_p4[0], "%.1f", sf_evict_per_s);
        if (sf_hit_per_ins >= 0.0) {
            snprintf(b_p4[1], sizeof b_p4[1], "%.4f", sf_hit_per_ins);
            snprintf(b_p4[2], sizeof b_p4[2], "%.4f", dir_lookup_per_ins);
            snprintf(b_p4[3], sizeof b_p4[3], "%.4f", dir_update_per_ins);
        }
    }
    snprintf(b_pbw, sizeof b_pbw, "%.4f", probe_bw);
    char b_w1b[24], b_w1m[16], b_w0b[24], b_w0m[16], b_wsh[16], b_wacc[16];
    b_w1b[0] = b_w1m[0] = b_w0b[0] = b_w0m[0] = b_wsh[0] = b_wacc[0] = '\0';
    if (cfg->sfb_dev) {
        snprintf(b_w1b, sizeof b_w1b, "0x%llx", (unsigned long long)e->dev->w1.base);
        snprintf(b_w1m, sizeof b_w1m, "%d", e->dev->k1);
        snprintf(b_wsh, sizeof b_wsh, "%d", e->walk_shadow_ok ? 1 : 0);
        if (e->dev->walk_acc_ok >= 0)
            snprintf(b_wacc, sizeof b_wacc, "%d", e->dev->walk_acc_ok);
    } else if (dev_press) {
        /* PORT-0-ONLY: port 1 walks nothing, so its two columns stay EMPTY --
         * a base of 0 there would name an address the device never issued.
         * The shadow verdict IS this cell's, and it is port 0's. */
        snprintf(b_wsh, sizeof b_wsh, "%d", e->walk_shadow_ok ? 1 : 0);
    }
    if ((cfg->sfb_dev || dev_press) && p0_arm) {
        snprintf(b_w0b, sizeof b_w0b, "0x%llx", (unsigned long long)e->dev->w0.base);
        snprintf(b_w0m, sizeof b_w0m, "%d", e->dev->k0);
    }
    /* THE RELEASE COLUMN CARRIES ITS OWN DOUBT.  A cell whose G14 failed keeps
     * the label it was ASKED for with a question mark on it: the run did drive
     * `victim`, and the reader has to be able to see both that intent and that
     * it was not proven.  Writing a bare `victim` would launder a failed gate
     * into a fact; writing `cleanevict` would invent a mechanism nobody
     * measured; leaving it empty would lose the cell's identity.  extract_sfb
     * carries the string through verbatim (ds §7). */
    if (cfg->release >= 0) {
        /* THE MIXTURE'S COLUMN IS THE HOST HALF'S RELEASE (ds §7), and G14
         * tests the DEVICE half's -- so a G14 verdict may never punctuate it.
         * (It cannot fire on a mixture line anyway, see G-M4 above; this says
         * why the exclusion is right rather than merely redundant.) */
        int unproven = dev_press && !cfg->mix_press
                    && cfg->press_sf == HI_SFB_SF_ALLOC
                    && (gate & HI_SFB_GATE_PRESS_SELF);
        snprintf(b_rel, sizeof b_rel, "%s%s",
                 unproven ? "" : HI_SFB_RELEASE_NAMES[cfg->release],
                 unproven ? HI_SFB_RELEASE_UNPROVEN : "");
        if (unproven && cfg->release != HI_SFB_REL_BY_VICTIM)
            snprintf(b_rel, sizeof b_rel, "%s?",
                     HI_SFB_RELEASE_NAMES[cfg->release]);
        /* The two literals are HI_SFB_RELEASE_UNPROVEN and
         * HI_SFB_PINFIT_UNPROVEN; the branch above already produces both by
         * construction ("pinfit" + "?"), and this asserts that rather than
         * spelling the string a second time. */
    } else b_rel[0] = '\0';
    if (rel == HI_SFB_REL_SAME_SET) snprintf(b_k, sizeof b_k, "%d", cfg->same_set_k);
    else b_k[0] = '\0';
    /* ---- schema 5's six (ds §7).  Empty where the cell did not measure. --- */
    char b_site[16], b_hint[16], b_alines[24], b_abandk[16];
    char b_phl[24], b_dops[32];
    snprintf(b_site, sizeof b_site, "%s", HI_SFB_SITE_NAMES[cfg->press_site]);
    /* press_hint is a DEVICE pressure's CXL.cache intent and nothing else: on
     * a host line there was no hint on the wire, so the column is empty rather
     * than repeating a default. */
    if (cfg->press_hint != HI_SFB_HINT_NONE)
        snprintf(b_hint, sizeof b_hint, "%s", HI_SFB_HINT_NAMES[cfg->press_hint]);
    else b_hint[0] = '\0';
    /* THE COLUMN IS THE FAMILY THIS CELL DROVE.  On the resident line the two
     * arms walk two families of different sizes, and a column that always
     * reported the resident one would make the nonres rows describe a run
     * that never happened. */
    snprintf(b_alines, sizeof b_alines, "%ld",
             (mixres && arm == HI_SFB_ARM_NONRES) ? e->arena_nr_n[rel]
                                                  : e->arena_n[rel]);
    snprintf(b_abandk, sizeof b_abandk, "%d", cfg->arena_band_k);
    /* Only `fwd.dev` has a pressure holder to be late. */
    if (have_phold)
        snprintf(b_phl, sizeof b_phl, "%" PRIu64, e->dev->press_late_blocks);
    else b_phl[0] = '\0';
    /* G14's denominator, and the x axis a device ladder is actually paced on. */
    if (dev_ops_per_s > 0.0) snprintf(b_dops, sizeof b_dops, "%.1f", dev_ops_per_s);
    else                     b_dops[0] = '\0';
    /* ---- schema 6's five (ds §14.8).  Empty where the cell did not measure,
     * and the whole set is empty on a run with no pin pool -- which is also
     * the run that emits schema 5 and does not have these columns at all. */
    char b_pw[16], b_pl[24], b_pg[24], b_prfo[32], b_fdev[24];
    b_pw[0] = b_pl[0] = b_pg[0] = b_prfo[0] = b_fdev[0] = '\0';
    if (cfg->pin_ways > 0) {
        snprintf(b_pw, sizeof b_pw, "%d", cfg->pin_ways);
        snprintf(b_pl, sizeof b_pl, "%ld", e->pin_n[rel]);
        snprintf(b_pg, sizeof b_pg, "%.3f", cfg->pin_gib_s);
        if (pin_rfo_per_s >= 0.0)
            snprintf(b_prfo, sizeof b_prfo, "%.1f", pin_rfo_per_s);
        /* f_dev is a PASS-4 quantity and needs a non-zero SF_EVICTION rate to
         * divide by.  Where either is missing the column stays EMPTY -- a 0
         * there would claim the device took none of the victims, which is a
         * measurement this row did not make. */
        if (f_dev >= 0.0) snprintf(b_fdev, sizeof b_fdev, "%.4f", f_dev);
    }
    /* ONE TAIL STRING, so the emitter below has ONE format for both schemas
     * and a schema-5 row comes out byte-identical to what it was before v2.1.
     * The leading comma belongs to the tail: without a pin pool the tail is
     * empty and the row ends at dev_ops_per_s, which is schema 5 exactly. */
    char b_row6[288];
    if (cfg->pin_ways > 0)
        snprintf(b_row6, sizeof b_row6, ",%s,%s,%s,%s,%s",
                 b_pw, b_pl, b_pg, b_prfo, b_fdev);
    else b_row6[0] = '\0';
    /* ---- schema 7's three (--clst) ------------------------------------- *
     * A schema-7 row ALWAYS has the pin columns in front of these, because
     * --clst only reaches this emitter on a device pressure and the header
     * selector puts schema 6's body under schema 7 whole.  When a --clst run
     * has no pin pool the five pin columns are the empty strings the block
     * above already wrote. */
    if (cfg->clst) {
        char b_snp[32], b_h2d[32], b_cok[8];
        if (window_s > 0.0) {
            snprintf(b_snp, sizeof b_snp, "%.1f",
                     (double)(cc1.host_valid_to_i - cc0.host_valid_to_i) / window_s);
            snprintf(b_h2d, sizeof b_h2d, "%.1f",
                     (double)(clst_snp1 - clst_snp0) / window_s);
        } else { b_snp[0] = b_h2d[0] = '\0'; }
        /* EMPTY until G18 has run, never 0: "not yet proven" and "proven not
         * to work" are different, and only the second voids the column. */
        if (e->clst_selftest < 0) b_cok[0] = '\0';
        else snprintf(b_cok, sizeof b_cok, "%d", e->clst_selftest > 0 ? 1 : 0);
        if (cfg->pin_ways == 0)
            snprintf(b_row6, sizeof b_row6, ",,,,,,%s,%s,%s",
                     b_snp, b_h2d, b_cok);
        else {
            char t[160];
            snprintf(t, sizeof t, "%s", b_row6);
            snprintf(b_row6, sizeof b_row6, "%s,%s,%s,%s", t, b_snp, b_h2d, b_cok);
        }
    }
    /* ---- schema 8's five (mixture-line ds §7) ---------------------------
     * A mixture run has no pin pool and no --clst (both are refused at parse),
     * so the eight columns in front of these are the empty strings the two
     * blocks above wrote -- spelled out here as five commas plus three,
     * because a schema-8 row must carry every schema-7 column whether it
     * measured them or not.
     *
     * The two COMMANDED rates go in as commanded even at the parked rung (0
     * and 0): they are the ladder's coordinates, not measurements.  The two
     * ACHIEVED rates are EMPTY where the cell did not measure them, never 0 --
     * a 0 there would say the generator ran and delivered nothing, which is
     * G-M1's failure and a different claim. */
    if (cfg->mix_press) {
        char b_mr[16], b_mh[24], b_md[24], b_bh[32], b_bd[32];
        /* THE RESIDENT LINE HAS NEITHER r NOR A COMMANDED DEVICE RATE, so
         * both columns go out EMPTY rather than as a 0 that would read as
         * "commanded to deliver nothing" (ds §7). */
        if (mixres) { b_mr[0] = b_md[0] = '\0'; }
        else {
            snprintf(b_mr, sizeof b_mr, "%.4f", cfg->mix_ratio);
            snprintf(b_md, sizeof b_md, "%.4f", mix_dev_mops);
        }
        snprintf(b_mh, sizeof b_mh, "%.4f", c->rung_gib_s);
        if (mix_bps_host >= 0.0) snprintf(b_bh, sizeof b_bh, "%.0f", mix_bps_host);
        else                     b_bh[0] = '\0';
        if (mix_bps_dev >= 0.0)  snprintf(b_bd, sizeof b_bd, "%.0f", mix_bps_dev);
        else                     b_bd[0] = '\0';
        snprintf(b_row6, sizeof b_row6, ",,,,,,,,,%s,%s,%s,%s,%s",
                 b_mr, b_mh, b_md, b_bh, b_bd);
    }
    /* ---- schema 9's six (mixture-resident ds §7) ------------------------ */
    char b_row9[192];
    b_row9[0] = '\0';
    if (mixres) {
        char b_top[24], b_mf[16], b_mps[32], b_flb[16];
        if (t_op_ns > 0.0)        snprintf(b_top, sizeof b_top, "%.1f", t_op_ns);
        else                      b_top[0] = '\0';
        if (dev_miss_frac >= 0.0) snprintf(b_mf, sizeof b_mf, "%.4f", dev_miss_frac);
        else                      b_mf[0] = '\0';
        if (dev_miss_per_s >= 0.0) snprintf(b_mps, sizeof b_mps, "%.1f", dev_miss_per_s);
        else                       b_mps[0] = '\0';
        if (f_dev_lb >= 0.0)      snprintf(b_flb, sizeof b_flb, "%.4f", f_dev_lb);
        else                      b_flb[0] = '\0';
        snprintf(b_row9, sizeof b_row9, ",%s,%d,%s,%s,%s,%s",
                 HI_SFB_MIX_ARM_NAMES[arm], cfg->arena_band_bits,
                 b_top, b_mf, b_mps, b_flb);
    }

    plat_report_csv_row(e->ctx->rep,
        "%d,%s,%s,%d,%d,"                       /* schema..cell_seq          */
        "unrel,,%.3f,%.4f,%s,"                  /* press_mode..stall         */
        ",,"                                    /* press_cover x2 (none)     */
        "once,%d,%.1f,%" PRIu64 ",%" PRIu64 "," /* holder_*                  */
        "%" PRIu64 ",%" PRIu64 ",%s,"           /* probe samples/dropped/bw  */
        "%.2f,%.2f,"                            /* solo                      */
        "%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,"        /* co_run                    */
        "%.2f,%.2f,"                            /* rec, delta                */
        "%s,%s,%s,%s,"                          /* fwd_*                     */
        "%s,%s,%s,%s,%s,"                       /* vcore                     */
        "%s,%s,%s,%s,%s,%s,%s,%s,%s,"           /* cha_group + s0/s1 sums    */
        "%s,%s,%s,%s,"                          /* imc                       */
        "%.6f,%lld,%u,"                         /* used_frac, pf, gate       */
        ",,"                                    /* press_late, press_dup     */
        "%s,%s,%s,%d,%d,%d,"                    /* press_sf..cha_y           */
        "%d,%d,"                                /* set_half probe/press      */
        "%ld,%d,%.4f,%.2f,"                     /* ring_*, purity, calib_s   */
        "%s,%s,%s,"                             /* chaX_*                    */
        "%s,%s,%s,"                             /* chaXreq_*                 */
        "%s,"                                   /* chaY_ins_per_s            */
        "%s,%s,%s,%s,"                          /* pass 2 reasons            */
        "%s,%s,%s,%s,"                          /* pass 3 reasons            */
        "%s,%s,%s,%s,"                          /* pass 4                    */
        "%d,"                                   /* pmon_pass                 */
        "%s,%s,%s,%s,%s,%s,"                    /* walk_* (device rows only) */
        "%s,%s,"                                /* press_release, same_set_k */
        "%s,%s,%s,%s,%s,%s"                     /* schema 5's six (ds §7)    */
        "%s"                                    /* schema 6's five (ds §14.8)*/
        "%s",                                   /* schema 9's six            */
        cfg->mixres ? HI_SCHEMA9_VERSION
                  : cfg->mix_press ? HI_SCHEMA8_VERSION
                  : cfg->clst ? HI_SCHEMA7_VERSION
                  : cfg->pin_ways > 0 ? HI_SCHEMA6_VERSION : HI_SCHEMA5_VERSION,
        e->run_id, cfg->row, c->rep, c->cell_seq,
        rung_gib, press_bw_csv, b_stall,
        cfg->nhcpu, cfg->holder_share_kib, late_blocks, kh.covered_lines,
        samples, dropped, b_pbw,
        db.p50, db.p95,
        dc.p50, dc.p25, dc.p75, dc.p95, dc.p99, dc.mean,
        da.p50, delta,
        b_fwd, b_ff, b_fn, b_fd,
        vcore_set_name(cfg->vcore_set),
        b_vce[0], b_vce[1], b_vce[2], b_vce[3],
        group >= 0 ? BW_PMON_GROUP_NAMES[group] : "",
        b_s0[0], b_s0[1], b_s0[2], b_s0[3],
        b_s1[0], b_s1[1], b_s1[2], b_s1[3],
        b_imc_rd, b_imc_wr, b_cas_op, b_cas_sw,
        0.0, g_pf_disabled, gate,
        HI_SFB_SF_NAMES[cfg->press_sf], HI_SFB_OWN_NAMES[cfg->press_own],
        HI_SFB_REL_NAMES[rel], cfg->cha_x, cfg->cha_x, cfg->cha_y,
        rel == HI_SFB_REL_SAME_SET ? -1 : HI_LISTS_SET_HALF_PROBE,
        rel == HI_SFB_REL_SAME_SET ? -1 : HI_LISTS_SET_HALF_PRESS,
        e->ring_n, cfg->ring_block, e->purity_min, cfg->list_calib_s,
        b_xins, b_xrej, b_xocc,
        b_qins, b_qrej, b_qocc,
        b_yins,
        b_r2[0], b_r2[1], b_r2[2], b_r2[3],
        b_r3[0], b_r3[1], b_r3[2], b_r3[3],
        b_p4[0], b_p4[1], b_p4[2], b_p4[3],
        c->pmon_pass,
        b_w1b, b_w1m, b_w0b, b_w0m, b_wsh, b_wacc,
        b_rel, b_k,
        b_site, b_hint, b_alines, b_abandk, b_phl, b_dops,
        b_row6, b_row9);

    /* ---- 13. the raw log ------------------------------------------------ */
    utc_now(ended, sizeof(ended));
    if (lf) {
        fprintf(lf, "ended=%s rc=%d gate=0x%x pf_0x1a4=0x%llx\n", ended, rc,
                gate, (unsigned long long)g_pf_disabled);
        fprintf(lf, "reset_s=%.2f window_s=%.3f laps=%.2f\n", t_reset, window_s,
                (double)final_block * (double)cfg->ring_block
                    / (double)(e->ring_n ? e->ring_n : 1));
        fprintf(lf, "solo_before p50=%.1f p95=%.1f n=%llu\n", db.p50, db.p95,
                (unsigned long long)db.n);
        fprintf(lf, "co_run      p50=%.1f p25=%.1f p75=%.1f p95=%.1f p99=%.1f "
                "n=%llu dropped=%llu buf_full=%d\n", dc.p50, dc.p25, dc.p75,
                dc.p95, dc.p99, (unsigned long long)samples,
                (unsigned long long)dropped, buf_full);
        fprintf(lf, "recovery    p50=%.1f n=%llu\n", da.p50,
                (unsigned long long)da.n);
        fprintf(lf, "delta_p50=%.1f ns; probe %.4f GiB/s; pressure %.4f GiB/s "
                "(target %s)\n", delta, probe_bw, press_bw,
                target_str(vt_s, sizeof(vt_s), c->rung_gib_s));
        fprintf(lf, "holder: %d cores, %llu lines swept in-window, probe "
                "late_blocks=%llu (G2 wants 0); holder overruns in-window %llu, "
                "iters %llu, done_block %llu, probe final_block %llu\n", cfg->nhcpu,
                (unsigned long long)(kh1.covered_lines - kh0.covered_lines),
                (unsigned long long)late_blocks,
                (unsigned long long)(kh1.overruns - kh0.overruns),
                (unsigned long long)(kh1.iters - kh0.iters),
                (unsigned long long)kh.done_block,
                (unsigned long long)final_block);
        if (cfg->vcore_set == BW_VCORE_SET_OFFCORE)
            fprintf(lf, "G1 NOT JUDGED (vcore_set=offcore; witness comes from "
                    "the block's xsnp arm).  offcore deltas: occ=%llu ins=%llu "
                    "clk=%llu l1d_pend=%llu\n",
                    (unsigned long long)vce[0], (unsigned long long)vce[1],
                    (unsigned long long)vce[2], (unsigned long long)vce[3]);
        else if (vc_net_ok)
            fprintf(lf, "G1 fwd/hop=%.4f (wants >= %.2f); fractions "
                    "fwd=%.4f none=%.4f dram=%.4f\n", fwd_hop,
                    HI_FWD_PER_HOP_MIN, fr_fwd, fr_none, fr_dram);
        else
            fprintf(lf, "G1 fwd/hop: UNAVAILABLE (the core counters did not "
                    "open) -- the forwarding witness cannot be computed\n");
        if (cha_ok) {
            fprintf(lf, "cha[%s] over the shutter window: X=%d(s%d) "
                    "%.0f/%.0f/%.0f/%.0f  X'=%d(s%d) %.0f/%.0f/%.0f/%.0f  "
                    "Y=%d %.0f/%.0f/%.0f/%.0f\n",
                    BW_PMON_GROUP_NAMES[group], cfg->cha_x, cfg->home_sock,
                    cx[0], cx[1], cx[2], cx[3], cfg->cha_x, cfg->req_sock,
                    cq[0], cq[1], cq[2], cq[3], cfg->cha_y,
                    cy[0], cy[1], cy[2], cy[3]);
            for (int k = 0; k < PLAT_CHA_SLOTS; k++)
                fprintf(lf, "  slot %d = %s\n", k,
                        bw_pmon_slot_name(group, k) ? bw_pmon_slot_name(group, k)
                                                    : "(unprogrammed)");
        } else {
            fprintf(lf, "cha: UNAVAILABLE -- every counter column is empty\n");
        }
        if (c->pmon_pass == 1 && x_ins_per_s >= 0.0)
            fprintf(lf, "G%d: CHA X %.0f ins/s, CHA Y %.0f ins/s, pressure "
                    "%.0f lines/s, rung-0 baseline %.0f/s -> %s\n",
                    same ? 10 : 8, x_ins_per_s, y_ins_per_s,
                    press_bw * (double)(1ULL << 30) / (double)HI_LINE,
                    e->base_ins[rel],
                    (!same && !have_base)
                        ? "NOT JUDGED (this ladder has no rung-0 pass-1 cell, "
                          "so G8 has no baseline for its upper bound)"
                    : (gate & HI_SFB_GATE_CONC) ? "FAIL"
                    : !(gate & HI_SFB_GATE_DIFF) ? "ok"
                    : hi_sfb_gate_diff_xquiet(x_ins_per_s, e->base_ins[rel])
                        ? "FAIL: the pressure did not land on CHA Y"
                        : "FAIL: CHA X is BUSIER than its rung-0 baseline.  "
                          "Read rxc_rej_x on this cell AND at rung 0 before "
                          "blaming the mechanism: a reject floor that is "
                          "already high with the pool PARKED means another "
                          "tenant is on this machine (hi_sfb.h, G8)");
        if (c->pmon_pass != 1 && denom <= 0.0)
            fprintf(lf, "NOTE: pass 1 has not run for this (rep, rung, rel), "
                    "so every per-insert ratio of this row is EMPTY rather "
                    "than divided by a guess\n");
        fprintf(lf, "pressure bins_gib_s:");
        for (int i = 0; i < nbins; i++) fprintf(lf, " %.2f", bins[i]);
        fprintf(lf, "\n");
        fflush(lf);
    }

    plat_report_say(e->ctx->rep,
        "[cell %4d] rep%d %-5s.%-5s %-8s p%d rung=%-7s bw=%6.2f  p50 %7.1f -> "
        "%7.1f (%+6.1f)  fwd/hop=%.2f late=%llu gate=0x%x\n",
        c->cell_seq, c->rep, HI_SFB_SF_NAMES[cfg->press_sf],
        HI_SFB_OWN_NAMES[cfg->press_own], HI_SFB_REL_NAMES[rel], c->pmon_pass,
        target_str(vt_s, sizeof(vt_s), c->rung_gib_s), press_bw, db.p50,
        dc.p50, delta, fwd_hop, (unsigned long long)late_blocks, gate);
    fflush(stdout);
    if (co_p50_out) *co_p50_out = dc.p50;
    }

done:
    v->holder = NULL;
    if (have_hold) hi_interf_stop(&hold);
    if (have_phold) { if (e->dev) e->dev->press_holder = NULL;
                      hi_interf_stop(&phold); }
    /* ds §9 item 6 asks for the flush at CELL END, and step 1 above already
     * covers every cell but one -- the LAST.  Leaving that one's copies in the
     * device would hand them to whatever runs next on this rig. */
    if (e->dev && dev_press) (void)hi_dev_flush(e->dev);
    if (e->pair) hi_pair_park(e->pair);
    else if (e->npw > 0) hip_park(e->pctl, e->pw, e->npw);
    if (lf) fflush(lf);
    *gate_out = gate;
    if (rc && co_p50_out) *co_p50_out = 0.0;
    return rc;
}

/* ds §5 G5, run AFTER the sweep.  For every (victim_target, group,
 * interf_target) triple, the three repetitions' co_p50 must span at most
 * HI_REP_SPREAD_MAX.  Returns the number of triples that failed and names
 * each of them in report.txt.
 *
 * WHY A RUN-LEVEL CHECK AND NOT A GATE BIT.  Reproducibility is a property
 * of a set of cells, not of one cell; a gate bit would have to be written
 * back into rows already emitted.  The CSV keeps every co_p50, so an
 * analysis can redo this from the artifact -- check_p1_l2f.py does. */
static int hi_spread_check(exp_ctx_t *ctx, const hi_cell_t *cells,
                           const double *p50, int ncells)
{
    int bad = 0;
    for (int i = 0; i < ncells; i++) {
        if (p50[i] <= 0.0) continue;
        /* Only the FIRST cell of a triple reports, so a 3-rep triple is
         * printed once rather than three times. */
        int first = 1;
        double lo = p50[i], hi = p50[i];
        int n = 1;
        for (int j = 0; j < ncells; j++) {
            if (j == i || p50[j] <= 0.0) continue;
            if (cells[j].group != cells[i].group) continue;
            if (cells[j].victim_target != cells[i].victim_target) continue;
            if (cells[j].interf_target != cells[i].interf_target) continue;
            if (j < i) { first = 0; break; }
            if (p50[j] < lo) lo = p50[j];
            if (p50[j] > hi) hi = p50[j];
            n++;
        }
        if (!first || n < 2 || lo <= 0.0) continue;
        double spread = hi / lo;
        if (spread > HI_REP_SPREAD_MAX) {
            bad++;
            plat_report_say(ctx->rep,
                "[G5] rep spread %.3f > %.2f over %d reps: group=%s vt=%.2f "
                "it=%.2f  p50 %.1f..%.1f ns\n", spread, HI_REP_SPREAD_MAX, n,
                HI_GROUP_NAMES[cells[i].group], cells[i].victim_target,
                cells[i].interf_target, lo, hi);
        }
    }
    if (!bad)
        plat_report_say(ctx->rep,
            "[G5] every repeated triple is within %.2f max/min\n",
            HI_REP_SPREAD_MAX);
    return bad;
}

/* ds 2026-08-21-ldir §5 G4, `shared` half: within one (press_op, rep) ladder,
 * press_cover must not fall by more than HI_COVER_ORDER_TOL between
 * consecutive rungs in plan order.  Run-level for the same reason G5 is.
 * Returns the number of violations and names each in report.txt. */
static int hi_cover_order_check(exp_ctx_t *ctx, const hi_cell_t *cells,
                                const double *cover, int ncells)
{
    int bad = 0;
    for (int i = 1; i < ncells; i++) {
        if (cells[i].rep != cells[i-1].rep
            || cells[i].press_op != cells[i-1].press_op) continue;
        if (cover[i] < 0.0 || cover[i-1] < 0.0) continue;
        if (cover[i] + HI_COVER_ORDER_TOL < cover[i-1]) {
            bad++;
            plat_report_say(ctx->rep,
                "[G4] press_cover fell %.4f -> %.4f from rung %.2f to %.2f "
                "(op=%s rep=%d)\n", cover[i-1], cover[i],
                cells[i-1].victim_target, cells[i].victim_target,
                HI_PRESS_OP_NAMES[cells[i].press_op], cells[i].rep);
        }
    }
    if (!bad)
        plat_report_say(ctx->rep, "[G4] press_cover is non-decreasing along "
                        "every (op, rep) ladder (tol %.2f)\n", HI_COVER_ORDER_TOL);
    return bad;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

static const plat_opt_t HI_OPTS[] = {
    { "row",                 PLAT_OPT_STR,  0,
      "h_s1dram (node-1 DRAM, victim s1) | h_s0dram (node-0 DRAM, victim s0 "
      "-- the mirror, no DIMMA1 exposure) | h_s0dram_far (node-0 DRAM, victim "
      "s1 -- the cross-socket one) | h_hdm (device HDM, victim s1, via "
      "hdm_discover) | h_hdm_far (device HDM, victim s0)" },
    { "groups",              PLAT_OPT_STR,  0,
      "comma list of none,unrel_rd,unrel_wr,behind_rd,behind_wr,"
      "inwin_rd,inwin_wr,ahead_rd,ahead_wr (behind/inwin HOLD their "
      "touches; behind_flush_*/inwin_flush_* are the archived clflushopt "
      "variants)" },
    { "interf-targets",      PLAT_OPT_STR,  0,
      "interferer-socket GiB/s rungs, e.g. \"1 4 unpaced\"" },
    { "victim-targets",      PLAT_OPT_STR,  0,
      "victim-socket pressure GiB/s rungs; 0 = pressure parked (the victim "
      "chases solo)" },
    { "reps",                PLAT_OPT_INT,  0, 0 },
    { "victim-cpu",          PLAT_OPT_INT,  0,
      "victim-socket cpu the chase runs on (s1, or s0 on --row h_s0dram)" },
    { "pressure-cpus",       PLAT_OPT_STR,  0,
      "victim-socket cpu list for the pressure workers; empty = no pressure" },
    { "interf-cpus",         PLAT_OPT_STR,  0,
      "interferer-socket cpu list for the pool; needs >= --interf-threads" },
    { "interf-threads",      PLAT_OPT_INT,  0, 0 },
    { "extent-bytes",        PLAT_OPT_STR,  0,
      "co-run single-pass extent; non-zero multiple of 2 MiB" },
    { "ring-bytes",          PLAT_OPT_STR,  0,
      "solo/recovery ring; power-of-two slot count, >= 8 MiB" },
    { "interf-region-bytes", PLAT_OPT_STR,  0, "the unrel_* region" },
    { "wb-blocks",           PLAT_OPT_INT,  0, "behind window Wb, in blocks" },
    { "wa-blocks",           PLAT_OPT_INT,  0, "ahead window Wa, in blocks" },
    { "pressure-ws-bytes",   PLAT_OPT_STR,  0, "per pressure worker" },
    { "chunk-bytes",         PLAT_OPT_STR,  0, "pressure chunk (the pacing unit)" },
    { "hops",                PLAT_OPT_INT,  0, "dependent loads per sample" },
    { "min-samples",         PLAT_OPT_INT,  0, "below this: HI_GATE_FEW_SAMPLES" },
    { "solo-s",              PLAT_OPT_DBL,  0, 0 },
    { "warmup-s",            PLAT_OPT_DBL,  0, 0 },
    { "sample-window-s",     PLAT_OPT_DBL,  0, 0 },
    { "recovery-s",          PLAT_OPT_DBL,  0, 0 },
    { "cha-group",           PLAT_OPT_STR,  0,
      "CHA counter group -> s0_e0..s1_e3 (BW_PMON_GROUPS): tor_drd "
      "(default, demand-read-miss TOR residency, ds §6) | snoop "
      "(SNOOP_RESP/SNOOPS_SENT/OSB/HITME, ds §6's SNOOP_RESP umask note)" },
    { "seed",                PLAT_OPT_U64,  0, 0 },
    { "strict",              PLAT_OPT_FLAG, 0,
      "exit non-zero if any cell sets a gate bit other than SATURATED" },
    /* APPEND ONLY below this line. opts[i].dst is wired by POSITION, and
     * nothing checks the pairing, so inserting an option mid-table re-binds
     * every later one -- an int would be written through a const char * slot
     * with no compiler warning. */
    { "w-in-blocks",         PLAT_OPT_INT,  0,
      "inwin window W_in, in blocks: the paced interferer draws from "
      "[cur, cur+W_in-1], the window the victim is inside (default 1)" },
    { "pin-uncore",          PLAT_OPT_INT,  0,
      "1 = pin the uncore ratio to 0x17 (2.3 GHz) for the whole run "
      "(default 1). The bw-lat probes this experiment is compared against "
      "all pin it; an unpinned uncore floats 0.8-2.3 GHz and moves y." },
    { "holder-cpus",         PLAT_OPT_STR,  0,
      "path1 v3 rows only: the HOLDER pool's cpu list. Each holder writes "
      "its stripe of the extent ahead of the probe, so the probe's read is a "
      "forward from that core's L2. Defaults to the --row's own list. "
      "The literal `none` runs an sfb DEVICE-probe row with NO holder pool "
      "at all (ablation ds section 2.2, F2): the ring is never written and "
      "every device read is served from memory instead of by snooping an M "
      "holder. G2 is then not judged and holder_mode reads `none`. Refused "
      "on every other row, whose measurement IS that forward." },
    { "pair-cpus",           PLAT_OPT_STR,  0,
      "path1 v3 rows only: the paired pressure generator, "
      "\"consumers/holders\" (e.g. \"37-44/45-52\"). Equal lengths; one "
      "pair = one consumer core + one pair-holder core. Defaults to the "
      "--row's own layout." },
    { "interf-chunk-lines",  PLAT_OPT_INT,  0,
      "lines per interferer thread per pacing wave (0 = the 256-line "
      "default; path1 v3 rows default to 16). The chunk is the BURST SIZE "
      "at a fixed rate -- a 256-line burst arrives too rarely for a p50 to "
      "meet it (path1 log.md 2026-08-20)." },
    { "press-mode",          PLAT_OPT_STR,  0,
      "gdir_* rows only: where the pressure pool draws its addresses. "
      "unrel (default) = its own region, disjoint from the probe's extent -- "
      "STRUCTURAL load. shared = the probe's own extent, a fixed --wa-blocks "
      "ahead of it -- SAME-ADDRESS competition, and its ceiling is the "
      "probe's own extent rate (~0.6 GiB/s), not the memory bandwidth." },
    { "press-op",            PLAT_OPT_STR,  0,
      "gdir_* rows only: rd (default) = the pressure loads, wr = it RFOs at "
      "+32 into the line. THE PROBE IS ALWAYS A READ -- this names the third "
      "party's operation, not the measured one." },
    { "holder-mode",         PLAT_OPT_STR,  0,
      "gdir_* rows only: off (default) = no holder, the line is genuinely "
      "cold and dir=I. stale (dir=A with no live copy) is designed but NOT "
      "implemented -- it needs a witness first (ds 2026-08-21 §11.1)." },
    /* ldir_* rows reuse --press-mode / --press-op / --holder-mode with their
     * own value sets (ds 2026-08-21-ldir §2): press-op takes rd | wr | rd,wr
     * (a LADDER, rep outermost), holder-mode takes once | redirty. */
    { "cover-cpu",           PLAT_OPT_INT,  0,
      "ldir_* rows, --press-mode shared only: cpu of the press_cover retire "
      "thread (hi_pair.h). Must be on the probe's socket and in no other "
      "role. Defaults to the row's (60)." },
    /* ---- the ldir_sf_busy rows (ds 2026-08-21-ldir-sf-busy).  APPEND ONLY,
     * like everything above this line: opts[i].dst is wired BY POSITION. --- */
    { "press-sf",            PLAT_OPT_STR,  0,
      "sfb_* rows: what the pressure makes the probe's snoop filter DO. "
      "fwd = every request HITS an existing entry and forwards (no "
      "allocation); alloc = every request MISSES and inserts a new entry. "
      "One invocation is one line of the figure." },
    { "press-owner",         PLAT_OPT_STR,  0,
      "sfb_* rows: DEPRECATED (ds §11 item 8), and it carried two facts at "
      "once, which is why the v1 axis was wrong. home -> --victim-owner host "
      "--press-site home; xsock -> --victim-owner host --press-site xsock; "
      "dev -> --victim-owner dev --press-site home. Kept so a v1 command line "
      "reproduces a v1 run; giving it AND the new flags inconsistently is "
      "refused." },
    { "cha-rel",             PLAT_OPT_STR,  0,
      "sfb_* rows: a COMMA LIST of diff|same|same_set. diff puts the "
      "pressure on the control CHA Y, same on the probe's CHA X but the other "
      "half of its SF sets, same_set in the probe's own sets. `same,diff` in "
      "ONE run is the point -- they are collected trial by trial so uncore "
      "drift cannot forge the difference. same_set must be alone (its probe "
      "ring is a different set of lines)." },
    { "cha-x",               PLAT_OPT_STR,  0,
      "sfb_* rows: the CHA under test. auto (default) hammers one line from "
      "the probe's core and takes the answer; a number pins it. Recorded in "
      "the manifest either way -- different CHAs sit at different mesh "
      "distances, so absolute latencies are comparable within a run and not "
      "across runs." },
    { "cha-y",               PLAT_OPT_STR,  0,
      "sfb_* rows: the CONTROL CHA for --cha-rel diff. auto (default) picks "
      "the non-X slice with the most lines in the scan pool." },
    { "ring-lines",          PLAT_OPT_INT,  0,
      "sfb_* rows: lines in the probe's ring (default 8192 = 512 KiB). With "
      "the holder pool's copies it must stay well inside the 24576 SF entries "
      "of one set-half, or the row measures capacity eviction." },
    { "ring-block",          PLAT_OPT_INT,  0,
      "sfb_* rows: ring entries per block (default 1024). The block is the "
      "holder's lead-window unit and the probe's cursor quantum; --hops must "
      "divide it, or a sample would straddle two blocks." },
    { "same-set-k",          PLAT_OPT_INT,  0,
      "sfb_* rows, --cha-rel same_set: how many adjacent SF sets the band "
      "holds (512|128|32; default 128). Smaller K makes probe and pressure "
      "meet in one set more often -- it is the dose axis." },
    { "same-set-band",       PLAT_OPT_INT,  0,
      "sfb_* rows: which band of K sets to use (default 0)." },
    { "walk-map",            PLAT_OPT_STR,  0,
      "sfb_* rows: the MEASURED PA->CHA / set map (addr_map.txt). Required: "
      "the lists are enumerated from it and re-verified against the machine "
      "(G7). A map with linear=0, an unverified set range or no high table is "
      "refused." },
    { "pmon-passes",         PLAT_OPT_STR,  0,
      "sfb_* rows: a comma list of the PMON passes to run (default 1,2,3,4). "
      "Pass 1 = ingress+TOR totals, 2 = the SF-attributed reject reasons, "
      "3 = the credit reasons, 4 = the pressure's self-witness. Passes 2-4 "
      "report per-insert ratios whose denominator is pass 1's, so a run "
      "without pass 1 leaves them empty." },
    { "pass34-all",          PLAT_OPT_FLAG, 0,
      "sfb_* rows: run passes 3 and 4 at EVERY rung. The default runs them at "
      "the first, middle and last rung only (ds §11 item 4) -- they are "
      "attribution and self-witness, not the result, and running them "
      "everywhere doubles a four-hour campaign." },
    { "sfb-bytes",           PLAT_OPT_STR,  0,
      "sfb_* rows: the hugepage pool the address lists are cut from (default "
      "512M). One 2 MiB page yields ~1024 lines per CHA, half per set-half, "
      "so the pool must be large enough for the ring AND the arena." },
    { "hammer-cpu",          PLAT_OPT_INT,  0,
      "sfb_* rows: the core that hammers lines to their CHA during "
      "calibration (G7). Must be on the HOME socket and in no other role; "
      "defaults to the row's." },
    { "ingress-side",        PLAT_OPT_STR,  0,
      "sfb_* rows, cross-socket only: which HOP pass 1 watches -- home "
      "(default; CHA X, entered over UPI through RRQ) or req (the "
      "requester-side slice X', entered through IRQ). One group cannot count "
      "both queues; run the row twice for both hops." },
    { "press-release",       PLAT_OPT_STR,  0,
      "sfb_* rows: how an `alloc` pressure's entry LEAVES the snoop filter -- "
      "victim (capacity), flush (the pool CLFLUSHes each line it read), "
      "cleanevict (the device). Defaults per cha_rel; same_set forces a "
      "bounded-footprint release and refuses `victim`. `assoc` is "
      "dcoh_set_assoc's (doc/specs/2026-08-24-dcoh-set-assoc-ds.zh.md): a "
      "device `alloc` that claims NO release, so G14 records the insert ratio "
      "instead of judging it. It needs --arena-band-k 1 and an explicit "
      "--arena-lines 2^k, and its arena is gated by G-B (one SF set, exactly "
      "2^k lines) instead of by G14's first half." },
    { "calib-only",          PLAT_OPT_FLAG, 0,
      "sfb_* rows: build and verify the address lists, report them, and exit "
      "WITHOUT running a cell. This is ds §4.3 step 2 -- it is also the "
      "cheapest way to find out that a map is stale." },
    /* ---- the ldir_sf_busy DEVICE rows (plan 2026-08-23).  APPEND ONLY. --- */
    { "bdf",                 PLAT_OPT_STR,  0,
      "sfb_interD_* / sfb_interCD_* rows: PCI BDF of the CXL device (default "
      "0000:bd:00.1). The probe is the device's port 1 walking a walker "
      "family; --victim-cpu names the host core that POLLS its cursor." },
    { "m2-log",              PLAT_OPT_STR,  0,
      "device rows: path of the M2 smoke log (tests/smoke/tgen_walk_shadow_test) "
      "this run relies on -- ds §4.3 step 0 (b). Recorded in the manifest, "
      "not verified. Required." },
    { "m3-dir",              PLAT_OPT_STR,  0,
      "device rows: the M3 walker_probe run directory whose G0 calibrated the "
      "PRQ witness -- ds §4.3 step 0 (c). Recorded, not verified. Required." },
    /* ---- the victim_owner axis (ds 2026-08-21-ldir-sf-busy v2, §2, §3.4).
     * APPEND ONLY, like everything above: opts[i].dst is wired BY POSITION. */
    { "victim-owner",        PLAT_OPT_STR,  0,
      "sfb_* rows: WHOSE snoop-filter entry the victim takes, which under "
      "`fwd` is just who the requester is. host (default) = a core of the "
      "home socket, so a back-invalidate is one mesh hop; dev = the CXL "
      "device on port 0, so it is a CXL link round trip. TWO VALUES ONLY: a "
      "core on the other socket has no entry in this CHA's SF at all -- that "
      "is --press-site, not an owner. mix = BOTH alloc generators in ONE cell "
      "at a fixed byte ratio (--mix-ratio), so a set holds both owners' "
      "entries and an insert can CROSS -- the mixture line, and `alloc` only "
      "(mixture-line ds 2026-08-26)." },
    { "press-site",          PLAT_OPT_STR,  0,
      "sfb_* rows: where a HOST requester sits -- home (default, CHA X's own "
      "IRQ) or xsock (over UPI, arriving on RRQ). NOT ON THE AXIS and not in "
      "the main figure: an xsock requester allocates nothing in CHA X's SF, "
      "so it is a PATH control (does loading UPI/RRQ/the directory make a "
      "bystander queue). Only with --victim-owner host." },
    { "dev-hint",            PLAT_OPT_STR,  0,
      "sfb_* rows, --victim-owner dev: port 0's CXL.cache intent. RdOwn "
      "(default) takes the line in E -- the state a host cold read also "
      "leaves, so the two alloc(victim) lines differ in the owner and not "
      "also in the state. RdShared is the cleanevict control's, and the "
      "fallback if G14 will not pass under RdOwn (ds §11 item 1)." },
    { "arena-lines",         PLAT_OPT_INT,  0,
      "sfb_* rows: lines in the PRESSURE's arena (0 = the generator's own "
      "default, ds §3.1: fwd.host 16384, alloc.host 65536, fwd.dev 8192, "
      "alloc.dev victim 2048, alloc.dev cleanevict 8192). A device arena must "
      "be a power of two -- it is a walker family truncated to its first "
      "2^k members." },
    { "arena-band-k",        PLAT_OPT_INT,  0,
      "sfb_* rows, --victim-owner dev: pack the arena into K adjacent SF sets "
      "INSIDE set-half 1 (0 = the whole half). alloc.dev(victim) defaults to "
      "32, which puts its 2048 lines 64 to a set -- over the 25 ways, so "
      "every insert victimises and the entry taken is the device's own. G14 "
      "checks the measured histogram; it is never assumed." },
    { "num-of-slices",       PLAT_OPT_INT,  0,
      "sfb_* rows, --press-release assoc: the CXL IP's NUM_OF_SLICES parameter "
      "(vendor user guide 763328 p.72 Table 38), RECORDED in the manifest and "
      "used nowhere. N* is a property of the DCOH geometry and that geometry "
      "is a build parameter, so a run that does not say which build it was "
      "taken on cannot be compared with the next one. Read it out of the .ip "
      "file, do not assume 2 (ds §8)." },
    { "campaign",            PLAT_OPT_STR,  0,
      "sfb_* rows: quick | normal (default). RECORDED, and it changes nothing "
      "else -- the short phases and the three rungs of a quick campaign come "
      "from the runner's flags (ds §4.1). It exists so extract_sfb.py can keep "
      "the demo figure and the paper figure in separate groups: a quick cell's "
      "PMON columns are 0.5 s windows and must not reach a figure." },
    /* ---- v2.1's pin construction (ds §14).  APPEND ONLY. ---------------- */
    { "pin-ways",            PLAT_OPT_INT,  0,
      "sfb_* rows, --victim-owner dev --press-sf alloc: P, the ways a HOST "
      "pool holds in EVERY set of the arena's band (0 = no pin pool, the "
      "default). The construction (ds §14): the device keeps N_dev = "
      "arena_lines / K lines per set and the host pins P more, so P + N_dev "
      "over 25 leaves the snoop filter no free way and the oldest entry -- the "
      "device's, since a DCOH hit never reaches the host to refresh it -- is "
      "the one it takes. 22 is the victim line, 21 its `pinfit` twin." },
    { "pin-gib-s",           PLAT_OPT_DBL,  0,
      "sfb_* rows, with --pin-ways: the pin pool's commanded consumer rate in "
      "GiB/s. REQUIRED when --pin-ways is given -- the pool's rate is what "
      "keeps its entries YOUNGER than the device's, and there is no default "
      "worth guessing (ds §14.5 step 3 measures it). 0 is legal and means the "
      "pool is spawned but PARKED: the static-pin point of that smoke, which "
      "is a different cell from having no pin pool." },
    { "clst",                PLAT_OPT_FLAG, 0,
      "sfb_* rows driving the device: arm the CLST monitor on the device "
      "family's PA span and count HOST -> DEVICE state changes per cell "
      "(column dev_snpinv_per_s). It is the only witness of a BACK-"
      "INVALIDATION: every host-side counter sees the device's RE-FETCH, "
      "which does not happen if the device never noticed. Costs a poll thread "
      "and it is a process singleton, so it is off by default." },
    { "clst-nofilter",       PLAT_OPT_FLAG, 0,
      "DIAGNOSTIC: arm the CLST monitor with the hardware ADDRESS filter OFF "
      "(the noise filter stays on). It exists to separate 'the monitor sees "
      "nothing' from 'the address filter excludes everything' -- the two look "
      "identical in the counters, and only the first is a result." },
    { "clst-cpu",            PLAT_OPT_INT,  0,
      "cpu for the CLST poll thread (default: the row's hammer core). It must "
      "be in no other role -- the poller spins." },
    /* ---- device_tracked_driver (ds 2026-08-25).  APPEND ONLY. ----------- */
    { "arena-port",          PLAT_OPT_INT,  0,
      "sfb_* rows, --victim-owner dev: which AXI port walks the pressure "
      "ARENA. 0 (default) = v2.1's port 0; 1 = the port every TRACKED run so "
      "far used (host_ws_knee, sf_evict_ack, dcoh_geometry). Refused with 1 "
      "on a device probe row, where port 1 is the ring "
      "(ds 2026-08-25-device-tracked-driver 3.3)." },
    { "arena-mode",          PLAT_OPT_STR,  0,
      "sfb_* rows, --victim-owner dev: pressure (default: open-loop wrap at "
      "the rung's Mop/s cap) or serialize (closed loop, one request in "
      "flight, the cap is ignored and TIMES = 2^24 - 2^k, so the arena STOPS "
      "BY ITSELF after ~2 s -- keep warmup + window under that, ds 3.3)." },
    { "poke-us",             PLAT_OPT_INT,  0,
      "sfb_* rows, --victim-owner dev: the freshness witness (ds 3.4). Every "
      "N us a host thread STORES one byte to the next arena line and CLFLUSHes "
      "it, inside the measured window only. 0 (default) = off. Needs "
      "--poke-cpu." },
    { "poke-cpu",            PLAT_OPT_INT,  0,
      "cpu for the poke thread; must be in no other role (sfb_intraC leaves "
      "62 and 63 free, ds 3.2)." },
    { "arena-band-bits",     PLAT_OPT_INT,  0,
      "sfb_* rows with --arena-band-k: a mask, in SET-INDEX space, of the bits "
      "the arena's band may vary over. 0 (default) = every bit, i.e. K "
      "ADJACENT sets. Use 2045 (0x7fd) to keep the band off PA[7], which the "
      "device's DCOH does not index on -- an adjacent 32-set band otherwise "
      "collapses into 16 DCOH buckets and the arena holds twice what was "
      "intended (device_cached_not_tracked section 12)." },
    /* ---- the MIXTURE line (mixture-line ds 2026-08-26).  APPEND ONLY. --- */
    { "mix-ratio",           PLAT_OPT_DBL,  0,
      "sfb_* rows, --victim-owner mix: r, the DEVICE's share of the delivered "
      "BYTE rate (default 0.5). The rung (--victim-targets) is the HOST "
      "half's GiB/s -- exactly the ladder the pure alloc.host line already "
      "measured, so the additive prediction's host term never has to "
      "extrapolate -- and the device half's Mop/s is solved from the two: "
      "bytes_dev = bytes_host * r / (1 - r), one op = 64 B. r must be in "
      "(0, 1): 0 and 1 are the two PURE lines and have their own runners." },
    { "mix-anchor-host",     PLAT_OPT_STR,  0,
      "sfb_* rows, --victim-owner mix: path of the SAME-DAY pure alloc.host "
      "run whose rung-0 base anchors the additive prediction (ds §4.3, gate "
      "G-M5). RECORDED IN THE MANIFEST, NOT VERIFIED -- the two pure lines on "
      "the figure were taken on different days and their rung-0 bases differ "
      "by ~4 ns, which is most of this line's ±5 ns resolution." },
    { "mix-anchor-dev",      PLAT_OPT_STR,  0,
      "the same for the pure alloc.dev:cleanevict run (ds §4.3)." },
    /* ---- v2.4 patch two (egress ds §13.3).  APPEND ONLY. -------------- */
    { "vcore-set",           PLAT_OPT_STR,  0,
      "sfb_* rows: which event set the probe core's four core-PMU counters "
      "carry. row (default) = the row's own G1 witness set (xsnp / remote). "
      "offcore = OFFCORE_REQUESTS_OUTSTANDING / OFFCORE_REQUESTS / CLK / "
      "L1D_PEND (egress ds section 13.3): the core-frame residency pair. "
      "Under offcore G1 is NOT judged, fwd_* stay empty and the manifest "
      "says g1_judged=false -- the campaign supplies G1 from a sibling xsnp "
      "arm in the same block." },
    /* ---- the MIXTURE-RESIDENT line (ds 2026-08-26-sfb-mixture-resident).
     * APPEND ONLY. --------------------------------------------------------*/
    { "mix-arm",             PLAT_OPT_STR,  0,
      "sfb_* rows, --victim-owner mix: a comma list of host_only|resident|"
      "nonres, INTERLEAVED INSIDE THE RUNG (mixture-resident ds §4.2). "
      "Giving it selects the RESIDENT line (schema 9) instead of the v1 "
      "byte-ratio line: the device runs closed-loop (--arena-mode serialize) "
      "so it has no commanded rate and no r, the band becomes MANDATORY so "
      "both halves land on the same K sets, and the reading is one arm MINUS "
      "another at the same rung. host_only parks port 0; resident is the "
      "N_dev = --arena-lines / K family that FITS the DCOH; nonres is the "
      "same band and the same host arena with a family --mix-nonres-mult "
      "times larger, which thrashes and hands its own entries back." },
    { "mix-nonres-mult",     PLAT_OPT_INT,  0,
      "--mix-arm nonres: how many times the resident family's line count the "
      "thrashing family holds (default 4, i.e. 4 x W per bucket). The band, "
      "the sets and the host arena are IDENTICAL to the resident arm's -- "
      "only the family size changes, which is the one variable the negative "
      "control is allowed to move." },
    { "t-hit-ns",            PLAT_OPT_DBL,  0,
      "--mix-arm: the DCOH's measured hit time for this hint, from "
      "dcoh_geometry's geometry.json (default 120.0). With --t-cold-ns it "
      "turns the device's closed-loop t_op into dev_miss_frac, which on the "
      "resident arm IS the back-invalidation rate -- the only witness there "
      "is, since CHA X's PRQ counters read 0 for port 0." },
    { "t-cold-ns",           PLAT_OPT_DBL,  0,
      "--mix-arm: the DCOH's measured miss time with no self-eviction to pay "
      "for, from geometry.json (default 517.5)." },
    { "dcoh-geom-src",       PLAT_OPT_STR,  0,
      "--mix-arm: path of the geometry.json --t-hit-ns / --t-cold-ns were "
      "read from. RECORDED IN THE MANIFEST, NOT PARSED -- so a run always "
      "says which calibration its miss fractions were computed against." },
    /* ---- E8a, the P1 / P3 host WRITE self-load (work order
     * 2026-09-02-round2 §E8a).  APPEND ONLY. ---------------------------- */
    { "probe-op",            PLAT_OPT_STR,  0,
      "ldir_* rows: what the TIMED unit is. read (default) = --hops dependent "
      "loads, the path1 v3 probe.  write = ONE store + MFENCE at "
      "+HI_STORE_OFF against the line the holder pool holds M, i.e. an RFO "
      "that has to pull the line out of another core -- the 'S1.S1_M.S1_W' "
      "primitive of cacheline_latency, measured under load.  write FORCES "
      "--hops 1 (one sample is one store), REQUIRES --holder-mode redirty "
      "(an RFO consumes the M state it measures, so the holder has to rebuild "
      "it), and makes G1 UNJUDGEABLE -- every fwd witness this probe owns is "
      "a load-retirement event (0xd1/0xd2/0xd3) and a store retires without "
      "one, so the run sets --vcore-set rfo and reports g1_judged=false." },
    { NULL, PLAT_OPT_INT, 0, 0 },
};

/* The cell table, printed by --dry-run and echoed into report.txt. */
static void print_plan(exp_ctx_t *ctx, const cfg_t *cfg, const hi_cell_t *cells,
                       int ncells)
{
    plat_report_say(ctx->rep,
        "[plan] %d cells = reps %d x victim_targets %d x "
        "(none + paced groups x %d rungs + ahead groups)\n",
        ncells, cfg->reps, cfg->nvtgt, cfg->nitgt);
    plat_report_say(ctx->rep,
        "   seq   rep  victim_target  group        interf_target  press_op\n");
    for (int i = 0; i < ncells; i++) {
        char vt[32], it[32];
        plat_report_say(ctx->rep, "  %4d  %4d  %13s  %-11s  %13s  %s\n",
                        cells[i].cell_seq, cells[i].rep,
                        target_str(vt, sizeof(vt), cells[i].victim_target),
                        HI_GROUP_NAMES[cells[i].group],
                        cells[i].group == HI_G_NONE
                            ? "-"
                            : target_str(it, sizeof(it), cells[i].interf_target),
                        cells[i].press_op == HI_PRESS_OP_NONE
                            ? "-" : HI_PRESS_OP_NAMES[cells[i].press_op]);
    }
}

/* The sfb cell table, printed by --dry-run and echoed into report.txt.  It
 * names the three axes that are FIXED for the whole invocation before it
 * lists the cells, because that is the part a reader of the artifact needs to
 * know and the CSV repeats on every row. */
#undef SFB_PROBE_DONE

static void print_sfb_plan(exp_ctx_t *ctx, const cfg_t *cfg,
                           const hi_sfb_cell_t *cells, int ncells)
{
    plat_report_say(ctx->rep,
        "[plan] %d cells = reps %d x rungs %d x arms %d x passes (%s) x "
        "cha_rel %d, cha_rel INNERMOST (ds §4.1: `same` and `diff` are "
        "collected trial by trial so uncore drift cannot forge their "
        "difference)\n",
        ncells, cfg->reps, cfg->nvtgt, cfg->narms > 0 ? cfg->narms : 1,
        cfg->pmon_passes_s, cfg->nrels);
    plat_report_say(ctx->rep,
        "[plan] this invocation is ONE line: press_sf=%s victim_owner=%s "
        "press_site=%s hint=%s release=%s arena=%ld lines band_k=%d "
        "campaign=%s%s\n",
        HI_SFB_SF_NAMES[cfg->press_sf], HI_SFB_OWN_NAMES[cfg->press_own],
        HI_SFB_SITE_NAMES[cfg->press_site],
        cfg->press_hint != HI_SFB_HINT_NONE
            ? HI_SFB_HINT_NAMES[cfg->press_hint] : "(host: none)",
        cfg->release >= 0 ? HI_SFB_RELEASE_NAMES[cfg->release] : "(none: fwd)",
        cfg->arena_lines_want, cfg->arena_band_k,
        cfg->campaign_quick ? "quick" : "normal",
        cfg->rels[0] == HI_SFB_REL_SAME_SET ? " same_set band" : "");
    if (cfg->mixres) {
        char arms[96]; arms[0] = '\0';
        for (int i = 0; i < cfg->narms; i++) {
            if (i) strncat(arms, ",", sizeof arms - strlen(arms) - 1);
            strncat(arms, HI_SFB_MIX_ARM_NAMES[cfg->mix_arms[i]],
                    sizeof arms - strlen(arms) - 1);
        }
        plat_report_say(ctx->rep,
            "[plan] MIXTURE-RESIDENT line (ds 2026-08-26-sfb-mixture-resident): "
            "arms %s inside the rung; band K=%d bits=%d -> N_dev=%ld per set "
            "against W=%d, nonres family %ld (x%d); host pool %ld lines = %d "
            "per set over the SAME K sets; device closed-loop, t_hit=%.1f "
            "t_cold=%.1f ns%s%s\n",
            arms, cfg->arena_band_k, cfg->arena_band_bits,
            cfg->arena_band_k ? cfg->arena_lines_want / cfg->arena_band_k : 0,
            HI_SFB_N_DEV_MAX, cfg->arena_lines_nr, cfg->mix_nonres_mult,
            cfg->mix_host_lines, HI_SFB_ALLOC_LINES_PER_SET,
            cfg->t_hit_ns, cfg->t_cold_ns,
            cfg->dcoh_geom_src ? " from " : "",
            cfg->dcoh_geom_src ? cfg->dcoh_geom_src : "");
    }
    if (cfg->pin_ways > 0)
        plat_report_say(ctx->rep,
            "[plan] v2.1 PIN construction (ds §14): pin_ways P=%d + N_dev=%ld "
            "= %ld against %d ways -> the filter %s; pin pool at %.2f GiB/s on "
            "\"%s\", consumers WRITE\n",
            cfg->pin_ways,
            cfg->arena_band_k ? cfg->arena_lines_want / cfg->arena_band_k : 0,
            cfg->pin_ways + (cfg->arena_band_k
                             ? cfg->arena_lines_want / cfg->arena_band_k : 0),
            HI_SFB_WAYS,
            cfg->release == HI_SFB_REL_BY_PINFIT ? "FITS (the twin control)"
                                                 : "must victimise",
            cfg->pin_gib_s, cfg->pair_cpus ? cfg->pair_cpus : "(row default)");
    if (cfg->dev_press)
        plat_report_say(ctx->rep,
            /* The arena's PORT is a parameter since device_tracked_driver
             * (ds 2026-08-25 §3.3), so the plan echo names the leg it will
             * actually be launched on rather than the historical "port 0". */
            "[plan] the DEVICE is the pressure: port %d %s %s, %s launch, "
            "poller cpu %d, pressure holder \"%s\"\n",
            cfg->arena_port, cfg->arena_serialize ? "serialize" : "pressure",
            cfg->press_hint != HI_SFB_HINT_NONE
                ? HI_SFB_HINT_NAMES[cfg->press_hint] : "?",
            cfg->dev_p0_only ? (cfg->arena_port ? "ONE-LEG (the arena on port 1, port 0 unarmed)"
                                                : "PORT-0-ONLY (port 1 unarmed)")
                             : "dual (port 1 is the probe)",
            cfg->dev_p0_only ? cfg->p0_poll_cpu : cfg->victim_cpu,
            cfg->press_holder_cpus_s ? cfg->press_holder_cpus_s : "(none)");
    plat_report_say(ctx->rep,
        cfg->mixres ? "   seq   rep           rung  arm        pass  cha_rel\n"
                    : "   seq   rep           rung  pass  cha_rel\n");
    for (int i = 0; i < ncells; i++) {
        char rg[32];
        if (cfg->mixres)
            plat_report_say(ctx->rep, "  %4d  %4d  %13s  %-9s  %4d  %s\n",
                            cells[i].cell_seq, cells[i].rep,
                            target_str(rg, sizeof(rg), cells[i].rung_gib_s),
                            HI_SFB_MIX_ARM_NAMES[cells[i].arm],
                            cells[i].pmon_pass, HI_SFB_REL_NAMES[cells[i].rel]);
        else
            plat_report_say(ctx->rep, "  %4d  %4d  %13s  %4d  %s\n",
                            cells[i].cell_seq, cells[i].rep,
                            target_str(rg, sizeof(rg), cells[i].rung_gib_s),
                            cells[i].pmon_pass, HI_SFB_REL_NAMES[cells[i].rel]);
    }
}

int main(int argc, char **argv)
{
    char started_utc[64], finished_utc[64];
    cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.row                 = NULL;
    /* -1 = NOT RESOLVED.  The cpu lists are parsed after the --dry-run early
     * return, so a dry run genuinely cannot know where the threads would land;
     * -1 says that, where a 0 would have claimed socket 0. */
    cfg.victim_pkg_actual   = -1;
    cfg.interf_pkg_actual   = -1;
    /* NULL = "resolve from --row" below.  The two families want different
     * defaults and the row is the only thing that knows which one applies:
     * a path1 v3 row has no behind_* (ds §3.3 -- the already-measured window
     * holds nothing to conflict over, the probe's read has already moved the
     * line) and no ahead_* (the ahead shape is the HOLDER pool there, and it
     * runs on every cell rather than being a group). */
    cfg.groups              = NULL;
    /* NULL / -1 = "resolve from --row", like cfg.groups and
     * cfg.victim_targets.  The path1 v3 rows fix the interferer at ONE rung
     * (2 GiB/s, ds §3.3) instead of sweeping it: their second axis is the
     * pressure ladder, and the interference condition is a curve label. */
    cfg.interf_targets      = NULL;
    /* NULL = "resolve from --row" below.  ds §7 asks for two victim rungs,
     * {0, a MID one}; that is what makes the default sweep 2 x 15 x 3 = 90
     * cells.  The mid rung has to be row-dependent because the two rows'
     * pressure scales differ ~10x, and it has to be a NUMBER rather than
     * "unpaced": at saturated s1 pressure the victim's cold read is already
     * queue-bound, which is exactly the regime that compresses the s0 delta
     * this experiment exists to measure, and HI_GATE_PRESS_OVR can never fire
     * for a negative target, so an unpaced rung also loses its pacing
     * witness.  The two numbers are the plan's own Task 9 command lines. */
    cfg.victim_targets      = NULL;
    cfg.reps                = 3;
    cfg.victim_cpu          = -1;
    cfg.pressure_cpus       = NULL;
    cfg.interf_cpus         = NULL;
    cfg.interf_threads      = -1;
    /* NULL = "resolve from --row" below: a path1 v3 row needs a LONGER extent
     * (its hops are faster, so one window eats more chain) and a SMALLER
     * unrel region, and the two together have to fit the node's 2 MiB
     * hugepage pool -- 5 GiB + 1 GiB would sit exactly on this rig's 3232
     * pages with nothing to spare. */
    cfg.extent_bytes        = NULL;
    cfg.ring_bytes          = "256M";
    cfg.interf_region_bytes = NULL;
    cfg.wb_blocks           = 2;
    cfg.wa_blocks           = -1;
    /* W_in = 1: the interferer draws only from the block the victim is
     * inside. Wider windows dilute the coherence conflict this group exists
     * to create -- at 2 GiB/s over one 2 MiB block every line is re-touched
     * ~1e3 times a second, and each extra block halves that. */
    cfg.w_in_blocks         = 1;
    cfg.pin_uncore          = 1;
    cfg.pressure_ws_bytes   = "128M";
    cfg.chunk_bytes         = "64K";
    cfg.hops                = 512;
    cfg.min_samples         = 300;
    cfg.solo_s              = 1.0;
    cfg.warmup_s            = 1.0;
    cfg.window_s            = 2.0;
    cfg.recovery_s          = 1.0;
    cfg.cha_group           = "tor_drd";
    cfg.seed_cli            = 1;
    cfg.strict              = 0;
    /* NULL = "resolve from --row", like cfg.victim_targets above; -1 on the
     * int means the same thing.  Every path1 v3 placement therefore lives in
     * HI_ROWS and a command line only has to name the row. */
    cfg.holder_cpus         = NULL;
    cfg.pair_cpus           = NULL;
    cfg.interf_chunk_lines  = -1;
    cfg.press_mode_s        = "unrel";
    cfg.press_op_s          = "rd";
    cfg.probe_op_s          = "read";
    cfg.holder_mode_s       = "off";
    /* ldir rows: the three strings above are re-read with ldir's value sets
     * below, and their gdir defaults are treated as "not given" there.  -1 =
     * "the row's cpu". */
    cfg.cover_cpu           = -1;
    /* ---- ldir_sf_busy defaults.  NULL / -1 = "resolve from --row", the same
     * convention every other family here uses. */
    cfg.press_sf_s          = "fwd";
    cfg.press_owner_s       = NULL;    /* the RETIRED spelling: unset       */
    cfg.victim_owner_s      = "host";
    cfg.press_site_s        = "home";
    cfg.dev_hint_s          = "RdOwn";
    cfg.campaign_s          = "normal";
    cfg.arena_lines_cli     = 0;       /* 0 = the generator's own default   */
    cfg.arena_band_k        = 0;       /* 0 = the whole set-half            */
    cfg.num_of_slices       = 0;       /* 0 = not recorded                  */
    cfg.press_hint          = HI_SFB_HINT_NONE;
    cfg.p0_poll_cpu         = -1;
    cfg.arena_block         = HI_SFB_ARENA_BLOCK;
    cfg.cha_rel_s           = "same,diff";
    cfg.cha_x_s             = "auto";
    cfg.vcore_set_s         = "row";
    cfg.cha_y_s             = "auto";
    cfg.walk_map            = NULL;
    cfg.pmon_passes_s       = "1,2,3,4";
    cfg.sfb_bytes           = "512M";
    cfg.ring_lines          = 8192;
    cfg.ring_block          = 1024;
    cfg.same_set_k          = 128;
    cfg.same_set_band       = 0;
    cfg.hammer_cpu          = -1;
    cfg.ingress_side_s      = "home";
    cfg.press_release_s     = NULL;    /* NULL = the cha_rel's own default  */
    cfg.calib_only          = 0;
    cfg.bdf_s               = "0000:bd:00.1";
    cfg.m2_log              = NULL;
    cfg.m3_dir              = NULL;
    cfg.pass34_all          = 0;
    cfg.release             = -1;
    cfg.pin_ways            = 0;
    cfg.pin_gib_s           = -1.0;    /* -1 = not given (ds §14.5)         */
    cfg.clst                = 0;
    cfg.clst_cpu            = -1;      /* -1 = the row's hammer core        */
    cfg.arena_port          = 0;
    cfg.arena_mode_s        = "pressure";
    cfg.arena_serialize     = 0;
    cfg.poke_us             = 0;
    cfg.poke_cpu            = -1;
    cfg.arena_band_bits     = 0;       /* 0 = every bit: the adjacent band  */
    /* the mixture line: r = 0.5 is ds §4.1's first campaign, and the two
     * anchor paths are recorded, never verified (ds §4.3). */
    cfg.mix_ratio_cli       = HI_SFB_MIX_RATIO_DEFAULT;
    cfg.mix_anchor_host     = NULL;
    cfg.mix_anchor_dev      = NULL;
    cfg.mix_press           = 0;
    cfg.mix_ratio           = HI_SFB_MIX_RATIO_DEFAULT;
    cfg.mix_host_lines      = 0;
    /* the mixture-resident line: absent by default, so an old command line
     * still gets the v1 byte-ratio line byte for byte. */
    cfg.mix_arm_s           = NULL;
    cfg.narms               = 0;
    cfg.mixres              = 0;
    cfg.mix_nonres_mult     = 4;       /* 4 x W per bucket = thrash        */
    cfg.arena_lines_nr      = 0;
    cfg.t_hit_ns            = 120.0;   /* geometry.json, owned hint        */
    cfg.t_cold_ns           = 517.5;
    cfg.dcoh_geom_src       = NULL;
    cfg.dev_release         = -1;
    cfg.cha_x = cfg.cha_y   = -1;
    cfg.list_purity_min     = -1.0;

    plat_opt_t opts[sizeof(HI_OPTS) / sizeof(HI_OPTS[0])];
    memcpy(opts, HI_OPTS, sizeof(opts));
    opts[0].dst  = &cfg.row;
    opts[1].dst  = &cfg.groups;
    opts[2].dst  = &cfg.interf_targets;
    opts[3].dst  = &cfg.victim_targets;
    opts[4].dst  = &cfg.reps;
    opts[5].dst  = &cfg.victim_cpu;
    opts[6].dst  = &cfg.pressure_cpus;
    opts[7].dst  = &cfg.interf_cpus;
    opts[8].dst  = &cfg.interf_threads;
    opts[9].dst  = &cfg.extent_bytes;
    opts[10].dst = &cfg.ring_bytes;
    opts[11].dst = &cfg.interf_region_bytes;
    opts[12].dst = &cfg.wb_blocks;
    opts[13].dst = &cfg.wa_blocks;
    opts[14].dst = &cfg.pressure_ws_bytes;
    opts[15].dst = &cfg.chunk_bytes;
    opts[16].dst = &cfg.hops;
    opts[17].dst = &cfg.min_samples;
    opts[18].dst = &cfg.solo_s;
    opts[19].dst = &cfg.warmup_s;
    opts[20].dst = &cfg.window_s;
    opts[21].dst = &cfg.recovery_s;
    opts[22].dst = &cfg.cha_group;
    opts[23].dst = &cfg.seed_cli;
    opts[24].dst = &cfg.strict;
    opts[25].dst = &cfg.w_in_blocks;
    opts[26].dst = &cfg.pin_uncore;
    opts[27].dst = &cfg.holder_cpus;
    opts[28].dst = &cfg.pair_cpus;
    opts[29].dst = &cfg.interf_chunk_lines;
    opts[30].dst = &cfg.press_mode_s;
    opts[31].dst = &cfg.press_op_s;
    opts[32].dst = &cfg.holder_mode_s;
    opts[33].dst = &cfg.cover_cpu;
    /* ldir_sf_busy, in the table's order (see the APPEND ONLY note above). */
    opts[34].dst = &cfg.press_sf_s;
    opts[35].dst = &cfg.press_owner_s;
    opts[36].dst = &cfg.cha_rel_s;
    opts[37].dst = &cfg.cha_x_s;
    opts[38].dst = &cfg.cha_y_s;
    opts[39].dst = &cfg.ring_lines;
    opts[40].dst = &cfg.ring_block;
    opts[41].dst = &cfg.same_set_k;
    opts[42].dst = &cfg.same_set_band;
    opts[43].dst = &cfg.walk_map;
    opts[44].dst = &cfg.pmon_passes_s;
    opts[45].dst = &cfg.pass34_all;
    opts[46].dst = &cfg.sfb_bytes;
    opts[47].dst = &cfg.hammer_cpu;
    opts[48].dst = &cfg.ingress_side_s;
    opts[49].dst = &cfg.press_release_s;
    opts[50].dst = &cfg.calib_only;
    opts[51].dst = &cfg.bdf_s;
    opts[52].dst = &cfg.m2_log;
    opts[53].dst = &cfg.m3_dir;
    /* v2's victim_owner axis, in the table's order. */
    opts[54].dst = &cfg.victim_owner_s;
    opts[55].dst = &cfg.press_site_s;
    opts[56].dst = &cfg.dev_hint_s;
    opts[57].dst = &cfg.arena_lines_cli;
    opts[58].dst = &cfg.arena_band_k;
    opts[59].dst = &cfg.num_of_slices;
    opts[60].dst = &cfg.campaign_s;
    /* v2.1's pin construction, in the table's order. */
    opts[61].dst = &cfg.pin_ways;
    opts[62].dst = &cfg.pin_gib_s;
    opts[63].dst = &cfg.clst;
    opts[64].dst = &cfg.clst_nofilter;
    opts[65].dst = &cfg.clst_cpu;
    /* device_tracked_driver, in the table's order. */
    opts[66].dst = &cfg.arena_port;
    opts[67].dst = &cfg.arena_mode_s;
    opts[68].dst = &cfg.poke_us;
    opts[69].dst = &cfg.poke_cpu;
    opts[70].dst = &cfg.arena_band_bits;
    /* the mixture line, in the table's order. */
    opts[71].dst = &cfg.mix_ratio_cli;
    opts[72].dst = &cfg.mix_anchor_host;
    opts[73].dst = &cfg.mix_anchor_dev;
    opts[74].dst = &cfg.vcore_set_s;
    /* the mixture-RESIDENT line, in the table's order. */
    opts[75].dst = &cfg.mix_arm_s;
    opts[76].dst = &cfg.mix_nonres_mult;
    opts[77].dst = &cfg.t_hit_ns;
    opts[78].dst = &cfg.t_cold_ns;
    opts[79].dst = &cfg.dcoh_geom_src;
    /* E8a, in the table's order. */
    opts[80].dst = &cfg.probe_op_s;

    /* --dry-run must be genuinely hardware-inert, even as root, even before
     * exp_init() gets to parse it: exp_init() always runs plat_preflight()
     * and only gates preflight's FAILURE VERDICT on dry_run
     * (src/platform/exp.c:144-148) -- pmon_unfreeze_all_pkgs()
     * (plat_preflight.c:62-86) itself still runs and still issues a real
     * WRMSR on MSR 0x2ff0 if PRE.unfreeze_pmon is set, dry-run or not. So the
     * decision has to be made from raw argv, before exp_init() is even
     * called. This is a deliberate divergence from the donor
     * (host_bw_lat_probe.c sets .unfreeze_pmon = 1 unconditionally): that
     * rig does not run concurrent campaigns, this one does, and a
     * "just checking the config" invocation must never write an MSR. The
     * option parser (plat_cli.c) only accepts exact "--name" tokens with no
     * "=value" form, so an exact-string scan matches its own parsing rules. */
    int dry_run_requested = 0, bar_needed = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i] && strcmp(argv[i], "--dry-run") == 0)
            dry_run_requested = 1;
        /* The DEVICE rows drive the FPGA, so their preflight must prove the
         * BAR is armed (a disarmed BAR reads all-ones and the walker's ID
         * gate would then report "no walker" for the wrong reason).  Decided
         * from raw argv for the same reason --dry-run is: it has to be known
         * before exp_init() runs preflight. */
        if (argv[i] && strcmp(argv[i], "--row") == 0 && i + 1 < argc) {
            const hi_row_desc_t *rd = hi_row_find(argv[i + 1]);
            if (rd && rd->sfb_dev) bar_needed = 1;
        }
    }
    const plat_pre_cfg_t PRE = {
        .need_root     = 1,   /* bw_alloc pagemap + mlock, /dev/cpu/N/msr     */
        .need_msr      = 1,   /* the 0x1a4 prefetch bracket                   */
        .need_bar      = bar_needed,   /* only the device rows drive the FPGA */
        /* Clear a leaked global PMON freeze on the way IN (donor:
         * host_bw_lat_probe.c:1317) -- but ONLY for a real run. A real
         * (non-dry-run) invocation may legitimately clear it even when it
         * goes on to REFUSE on a bad argument afterward: that is this run's
         * own honest "clear a leak before anything else touches the box"
         * intent, same as the donor. A --dry-run invocation must not, even
         * as root -- see the loop above. */
        .unfreeze_pmon = dry_run_requested ? 0 : 1,
    };
    exp_ctx_t *ctx = exp_init(argc, argv, "home_interf_probe",
                              "home_interference: s0 coherence traffic vs. an "
                              "s1 gdir-access victim (spec: "
                              "doc/specs/2026-08-18-home-interference-ds.zh.md)",
                              opts, &PRE);
    if (!ctx) return 1;
    utc_now(started_utc, sizeof(started_utc));

    int           rc_exit  = 0;
    int           ncells   = 0;
    int           npw      = 0;
    int           victim_up = 0;
    int           victim_targets_from_row = 0;
    int           cells_completed = 0, cells_failed = 0;
    bw_buf_t     *b_ring = NULL, *b_ext = NULL, *b_unrel = NULL, *b_press = NULL;
    hi_cell_t    *cells  = NULL;
    /* DECLARED HERE, not at the plan, because the ~30 parse-level refusals
     * above jump straight to `out:` -- which frees it.  A declaration further
     * down would be jumped OVER, and the free would run on an indeterminate
     * pointer. */
    hi_sfb_cell_t *sfb_cells = NULL;
    int            n_sfb     = 0;
    hip_worker_t *pw     = NULL;
    /* GDir `shared` coverage state, allocated with the pressure pool and
     * freed at the end of main: one counter per extent block, one 4 KiB line
     * bitmap per worker. */
    _Atomic uint32_t *press_cov = NULL;
    uint64_t         *press_bm  = NULL;
    hip_ctl_t     pctl;
    env_t         env;
    bw_imc_t             *imc = NULL;   /* home-socket iMC CAS (plan Task 7) */
    plat_cha_sampler_t   *cha = NULL;   /* --cha-group sampler (plan Task 7) */
    bw_buf_t     *b_pair = NULL;        /* path1 v3: the pair arena, ds §3.4 */
    bw_buf_t     *b_sfb  = NULL;        /* sfb: the hugepages the lists come from */
    plat_cha_t   *chah   = NULL;        /* sfb: the per-CHA counters          */
    hi_pair_pool_t pairp;
    int           pair_up = 0;
    bw_vcore_t   *vcore = NULL;         /* path1 v3: the G1 witness          */
    bw_core_pend_t *press_lvl = NULL;   /* ldir: consumer load levels        */
    double       *cell_cover = NULL;    /* ldir: the G4 order-check input    */
    int           g4_bad = 0;
    double       *cell_p50 = NULL;      /* path1 v3: the G5 input            */
    int           g5_bad = 0;

    memset(&pctl, 0, sizeof(pctl));
    memset(&env, 0, sizeof(env));
    memset(&pairp, 0, sizeof(pairp));

    /* ---- parse-level checks: no hardware, no root, all seen by --dry-run - */
    cfg.rowd = hi_row_find(cfg.row);
    if (!cfg.rowd) {
        int i;
        fprintf(stderr, "REFUSED: --row must be one of:");
        for (i = 0; i < HI_NROWS; i++) fprintf(stderr, " %s", HI_ROWS[i].name);
        fprintf(stderr, "\n  (ds §5; the d_hdm row is Part 2 and is not "
                "implemented)\n");
        rc_exit = 1;
        goto out;
    }
    /* THE ROW FIXES THE TOPOLOGY, not the CLI.  These two carry what the row
     * ASKS FOR; what actually happened is resolved from the cpu lists below
     * and recorded separately.  Resolved here, at parse level, because the
     * placement checks run BEFORE the memory node is resolved and because
     * --dry-run must record it. */
    cfg.victim_pkg = cfg.rowd->victim_pkg;
    /* THE INTERFERER FOLLOWS THE HOLDERS ON A path1 v3 ROW, not "the other
     * socket".  ds §2: holder socket = interferer socket = pair-holder
     * socket, because the conflict has to land on the cache the probe reads
     * FROM.  On p1_intraC that puts the interferer on the victim's OWN
     * socket, which every h_* row forbids -- so the placement warning below
     * has to be told which package to expect rather than deriving it. */
    cfg.l2f        = cfg.rowd->l2f;
    cfg.gdir       = cfg.rowd->gdir;
    cfg.ldir       = cfg.rowd->ldir;
    cfg.vcore_set  = cfg.rowd->vcore_set;
    /* --vcore-set (egress ds §13.3).  The row picks the G1 witness set; P8
     * swaps in the offcore residency pair on the SAME cells and gives up G1
     * for that run, which the manifest has to say out loud. */
    if (strcmp(cfg.vcore_set_s, "offcore") == 0) {
        if (!cfg.l2f || cfg.vcore_set < 0) {
            fprintf(stderr, "REFUSED: --vcore-set offcore on a row that carries no "
                    "core witness (l2f=%d vcore_set=%d)\n", cfg.l2f, cfg.vcore_set);
            rc_exit = 1; goto out;
        }
        cfg.vcore_set = BW_VCORE_SET_OFFCORE;
    } else if (strcmp(cfg.vcore_set_s, "rfo") == 0) {
        /* E8a.  The WRITE probe's set: the offcore RFO queue instead of the
         * DEMAND_DATA_RD pair, because a store generates no data-read
         * request.  Like `offcore` it gives up G1 for the run. */
        if (!cfg.l2f || cfg.vcore_set < 0) {
            fprintf(stderr, "REFUSED: --vcore-set rfo on a row that carries no "
                    "core witness (l2f=%d vcore_set=%d)\n", cfg.l2f, cfg.vcore_set);
            rc_exit = 1; goto out;
        }
        cfg.vcore_set = BW_VCORE_SET_RFO;
    } else if (strcmp(cfg.vcore_set_s, "row") != 0) {
        fprintf(stderr, "REFUSED: --vcore-set %s (row | offcore | rfo)\n", cfg.vcore_set_s);
        rc_exit = 1; goto out;
    }
    cfg.interf_pkg = cfg.rowd->holder_pkg >= 0 ? cfg.rowd->holder_pkg
                                               : 1 - cfg.victim_pkg;
    if (cfg.l2f) {
        if (!cfg.holder_cpus) cfg.holder_cpus = cfg.rowd->holder_cpus;
        /* NOT on an sfb row: there the pair layout follows --press-owner (the
         * pair-HOLDER moves to the other socket for `xsock`), and that option
         * is resolved further down.  Pre-filling it here would make the
         * xsock default unreachable. */
        if (!cfg.pair_cpus && !cfg.rowd->sfb)
            cfg.pair_cpus = cfg.rowd->pair_cpus;
        if (!cfg.interf_cpus) cfg.interf_cpus = cfg.rowd->interf_cpus;
        if (cfg.victim_cpu < 0) cfg.victim_cpu = cfg.rowd->probe_cpu;
        /* ds §3.3.  A path1 v3 row that silently ran the 256-line default
         * would not be comparable with any other cell of the same campaign
         * (hi_interf.h: "runs are comparable only at equal chunk_lines"). */
        if (cfg.interf_chunk_lines < 0) cfg.interf_chunk_lines = 16;
        /* ds §4's defaults for this family.  Wa = 2 blocks, not 4: the
         * per-holder pending footprint is Wa x 2 MiB / holders and has to fit
         * one L2, so Wa is a capacity knob here rather than a head-start one
         * (ds §2, §11.2). */
        if (cfg.wa_blocks < 0)      cfg.wa_blocks      = 2;
        if (cfg.interf_threads < 0) cfg.interf_threads = 4;
        if (!cfg.interf_targets)    cfg.interf_targets = "2";
    } else {
        /* PARSE LEVEL, so --dry-run sees it: the resource-level checks below
         * run after the dry-run early return, and a dry run that accepted
         * --holder-cpus on an h_* row would print a plan for a topology the
         * real run refuses. */
        if (cfg.holder_cpus || cfg.pair_cpus) {
            fprintf(stderr, "REFUSED: --holder-cpus / --pair-cpus are path1 v3 "
                    "options and --row %s has no holder pool\n", cfg.row);
            rc_exit = 1;
            goto out;
        }
        if (cfg.interf_chunk_lines < 0) cfg.interf_chunk_lines = 0; /* 256 */
        if (cfg.wa_blocks < 0)
            /* Wa on a GDir row is neither a head start nor a capacity cap: it
             * is the LEAD DISTANCE, i.e. how old a pressure-touched line is
             * when the probe reaches it (ds 2026-08-21 §2.4).  2 blocks keeps
             * the line hot -- the setting that is comparable with path2's own
             * w_in=1 inwin result, which is the prior this curve has to agree
             * with (ds §3.2).  ds's own default of 64 belongs to the rejected
             * "pressure re-walks the window" reading; see plan §0.4. */
            cfg.wa_blocks = cfg.gdir ? 2 : 4;
        if (cfg.interf_threads < 0) cfg.interf_threads = 16;
        if (!cfg.interf_targets)    cfg.interf_targets = "1 4 unpaced";
    }
    /* ---- the LDir rows (ds 2026-08-21-ldir §2, §3.2, §3.4) -------------- *
     * PARSE LEVEL, so --dry-run sees every refusal.  The three strings are
     * the GDir rows' options re-read with ldir's value sets; a gdir default
     * ("unrel" / "rd" / "off") is what an absent option looks like, so it is
     * resolved, not refused -- except holder-mode "off", which has no
     * meaning here and maps to the mode's default. */
    if (cfg.ldir) {
        int press_mode_given = strcmp(cfg.press_mode_s, "unrel") != 0;
        if (!press_mode_given) cfg.press_mode_s = "shared";   /* ds §4.1: only shared runs */
        if (!strcmp(cfg.press_mode_s, "shared"))     cfg.press_shared = 1;
        else if (!strcmp(cfg.press_mode_s, "unrel")) cfg.press_shared = 0;
        else {
            fprintf(stderr, "REFUSED: --press-mode %s (unrel|shared)\n",
                    cfg.press_mode_s);
            rc_exit = 1;
            goto out;
        }
        /* --press-mode unrel has to be asked for by NAME on a ldir row: the
         * gdir default string IS "unrel", so "absent" and "unrel" are the
         * same text.  Resolve it through an explicit token instead: the
         * runner and the README say `--press-mode unrel` -- and that is the
         * string we just turned into shared.  Re-read argv for the literal
         * option so an explicit `unrel` survives. */
        for (int i = 1; i + 1 < argc; i++)
            if (argv[i] && !strcmp(argv[i], "--press-mode")
                && argv[i + 1] && !strcmp(argv[i + 1], "unrel")) {
                cfg.press_mode_s = "unrel";
                cfg.press_shared = 0;
            }
        if (!strcmp(cfg.holder_mode_s, "off"))
            cfg.holder_mode_s = cfg.press_shared ? "redirty" : "once";
        if (!strcmp(cfg.holder_mode_s, "once"))         cfg.holder_redirty = 0;
        else if (!strcmp(cfg.holder_mode_s, "redirty")) cfg.holder_redirty = 1;
        else {
            fprintf(stderr, "REFUSED: --holder-mode %s (once|redirty on a ldir "
                    "row)\n", cfg.holder_mode_s);
            rc_exit = 1;
            goto out;
        }
        /* --probe-op (E8a).  Resolved here, inside the ldir branch, because
         * the write probe needs the holder pool and the holder pool only
         * exists on these rows. */
        if (!strcmp(cfg.probe_op_s, "read"))       cfg.probe_write = 0;
        else if (!strcmp(cfg.probe_op_s, "write")) cfg.probe_write = 1;
        else {
            fprintf(stderr, "REFUSED: --probe-op %s (read|write on a ldir "
                    "row)\n", cfg.probe_op_s);
            rc_exit = 1;
            goto out;
        }
        if (cfg.probe_write) {
            /* Three things the write probe cannot be asked to do, each
             * REFUSED rather than silently corrected -- except --hops, which
             * is corrected loudly because 512 is the repo-wide default and
             * every caller would otherwise have to remember. */
            if (cfg.hops != 1) {
                fprintf(stderr, "[probe-op write] --hops %d -> 1: one sample "
                        "is one store + MFENCE, there is no dependent chain "
                        "to lengthen\n", cfg.hops);
                cfg.hops = 1;
            }
            if (!cfg.holder_redirty) {
                fprintf(stderr, "REFUSED: --probe-op write needs --holder-mode "
                        "redirty -- an RFO CONSUMES the M state it measures, "
                        "so a `once` holder makes every sample after the first "
                        "lap a plain L1 hit\n");
                rc_exit = 1;
                goto out;
            }
            if (cfg.rowd->sfb) {
                fprintf(stderr, "REFUSED: --probe-op write is a ldir_* row "
                        "option; the sfb_* rings are read probes (their G1 "
                        "and their whole SF story are load-side)\n");
                rc_exit = 1;
                goto out;
            }
            /* G1 is load-retirement only, so a write run must not pretend to
             * judge it.  --vcore-set rfo is the substitute witness. */
            if (!strcmp(cfg.vcore_set_s, "row")) {
                fprintf(stderr, "[probe-op write] --vcore-set row -> rfo: "
                        "every fwd witness this row owns is a load-retirement "
                        "event and a store retires without one\n");
                cfg.vcore_set   = BW_VCORE_SET_RFO;
                cfg.vcore_set_s = "rfo";
            }
        }
        /* press_op: a comma list under shared (rep outermost, ds §4.2);
         * `unrel` has exactly one line (ds §2) and writes `rd`. */
        {
            /* "rd" is also the gdir default string, so an EXPLICIT
             * `--press-op rd` has to be told apart from an absent option by
             * re-reading argv (same as --press-mode unrel above). */
            int op_given = strcmp(cfg.press_op_s, "rd") != 0;
            for (int i = 1; i + 1 < argc; i++)
                if (argv[i] && !strcmp(argv[i], "--press-op")) op_given = 1;
            if (!op_given && cfg.press_shared) cfg.press_op_s = "rd,wr";
            /* `unrel` + `wr` WAS refused (ds 2026-08-21-ldir §2: unrel has one
             * line).  E8a opens it, because the write self-load needs exactly
             * that combination: the pressure has to be the SAME kind of
             * traffic the probe is, and for a write probe that is 16 pair
             * consumers RFO-ing the lines their pair holders keep M -- which
             * is `unrel` (each pair on its own buffers), not `shared` (the
             * consumers walking the PROBE's lead window, which is the
             * targeted-pressure experiment).  Nothing new is built for it:
             * hp_write_chunk() / hp_write_chunk_list() have always been on the
             * paired path (hi_pair.c), and hi_pair_release2() has always been
             * called with press_op == HI_PRESS_OP_WR; only this refusal stood
             * in front of them.  A comma LIST still needs `shared` -- under
             * unrel the ladder has one line, which is what §2 was really
             * about. */
            if (!cfg.press_shared && strchr(cfg.press_op_s, ',')) {
                fprintf(stderr, "REFUSED: --press-op %s -- a rd,wr LADDER "
                        "needs --press-mode shared (ds 2026-08-21-ldir §2: "
                        "unrel has one line).  Under unrel pick one.\n",
                        cfg.press_op_s);
                rc_exit = 1;
                goto out;
            }
            char buf[32];
            snprintf(buf, sizeof(buf), "%s", cfg.press_op_s);
            cfg.npress_ops = 0;
            for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
                hi_press_op_t op = !strcmp(tok, "rd") ? HI_PRESS_OP_RD
                                 : !strcmp(tok, "wr") ? HI_PRESS_OP_WR
                                 : HI_PRESS_OP_NONE;
                if (op == HI_PRESS_OP_NONE || cfg.npress_ops >= 2) {
                    fprintf(stderr, "REFUSED: --press-op must be rd, wr or "
                            "rd,wr on a ldir row\n");
                    rc_exit = 1;
                    goto out;
                }
                cfg.press_ops[cfg.npress_ops++] = op;
            }
        }
        if (cfg.cover_cpu < 0) cfg.cover_cpu = cfg.rowd->cover_cpu;
        /* ds 2026-08-21-ldir §2: the interferer is RETIRED -- the third party
         * IS the pressure.  Any group but `none` would start a second pool
         * on the extent under a label schema 3 cannot carry. */
        if (cfg.groups && strcmp(cfg.groups, "none") != 0) {
            fprintf(stderr, "REFUSED: --row %s retires the interferer (ds "
                    "2026-08-21-ldir §2); --groups must be none\n", cfg.row);
            rc_exit = 1;
            goto out;
        }
        cfg.groups = "none";
    }
    /* ---- the ldir_sf_busy rows (ds 2026-08-21-ldir-sf-busy) ------------- *
     * PARSE LEVEL, so --dry-run sees every refusal.  Everything here is
     * decided before a page is allocated or a thread is spawned. */
    cfg.sfb = cfg.rowd->sfb;
    if (cfg.sfb) {
        int v;
        if ((v = hi_sfb_sf_parse(cfg.press_sf_s)) < 0) {
            fprintf(stderr, "REFUSED: --press-sf %s (fwd|alloc; `nc` was "
                    "retired 2026-08-22, ds §11 item 10)\n", cfg.press_sf_s);
            rc_exit = 1; goto out;
        }
        cfg.press_sf = (hi_sfb_sf_t)v;
        /* THE AXIS, and the retired spelling that used to carry two facts in
         * one word (ds §0, §2).  --press-owner is honoured so a v1 command
         * line reproduces a v1 run; giving it TOGETHER with an explicit new
         * flag that disagrees is REFUSED rather than resolved by precedence,
         * because either resolution silently runs a different cell than one of
         * the two spellings asked for. */
        {
            int own_given = 0, site_given = 0;
            for (int i = 1; i + 1 < argc; i++) {
                if (!argv[i]) continue;
                if (!strcmp(argv[i], "--victim-owner")) own_given  = 1;
                if (!strcmp(argv[i], "--press-site"))   site_given = 1;
            }
            if ((v = hi_sfb_own_parse(cfg.victim_owner_s)) < 0) {
                fprintf(stderr, "REFUSED: --victim-owner %s (host|dev).  A core "
                        "on the other socket is NOT an owner -- CHA X's snoop "
                        "filter has no entry for it -- that is --press-site "
                        "xsock (ds §2)\n", cfg.victim_owner_s);
                rc_exit = 1; goto out;
            }
            cfg.press_own = (hi_sfb_own_t)v;
            if ((v = hi_sfb_site_parse(cfg.press_site_s)) < 0) {
                fprintf(stderr, "REFUSED: --press-site %s (home|xsock)\n",
                        cfg.press_site_s);
                rc_exit = 1; goto out;
            }
            cfg.press_site = (hi_sfb_site_t)v;
            if (cfg.press_owner_s) {
                hi_sfb_own_t  aown; hi_sfb_site_t asite;
                if (hi_sfb_owner_v1_parse(cfg.press_owner_s, &aown, &asite) != 0) {
                    fprintf(stderr, "REFUSED: --press-owner %s (home|xsock|dev; "
                            "DEPRECATED -- use --victim-owner / --press-site)\n",
                            cfg.press_owner_s);
                    rc_exit = 1; goto out;
                }
                if ((own_given && aown != cfg.press_own)
                    || (site_given && asite != cfg.press_site)) {
                    fprintf(stderr, "REFUSED: --press-owner %s means "
                            "--victim-owner %s --press-site %s, and that "
                            "disagrees with the flags also given (%s / %s).  "
                            "Give one spelling or the other\n",
                            cfg.press_owner_s, HI_SFB_OWN_NAMES[aown],
                            HI_SFB_SITE_NAMES[asite],
                            HI_SFB_OWN_NAMES[cfg.press_own],
                            HI_SFB_SITE_NAMES[cfg.press_site]);
                    rc_exit = 1; goto out;
                }
                cfg.press_own  = aown;
                cfg.press_site = asite;
                fprintf(stderr, "[deprecated] --press-owner %s: mapped to "
                        "--victim-owner %s --press-site %s (ds §11 item 8; "
                        "this alias goes away after the v2 campaign)\n",
                        cfg.press_owner_s, HI_SFB_OWN_NAMES[aown],
                        HI_SFB_SITE_NAMES[asite]);
            }
        }
        /* Port 0's CXL.cache intent.  The WORD is checked here; which hint a
         * cell actually issues is resolved after the release is known, below
         * -- ds §3.4 gives a different one to each of the three device cells
         * and two of them are decided by the release. */
        if (hi_sfb_hint_parse(cfg.dev_hint_s) < 0) {
            fprintf(stderr, "REFUSED: --dev-hint %s (RdOwn|RdShared)\n",
                    cfg.dev_hint_s);
            rc_exit = 1; goto out;
        }
        if (!strcmp(cfg.campaign_s, "quick"))       cfg.campaign_quick = 1;
        else if (!strcmp(cfg.campaign_s, "normal")) cfg.campaign_quick = 0;
        else {
            fprintf(stderr, "REFUSED: --campaign %s (quick|normal)\n",
                    cfg.campaign_s);
            rc_exit = 1; goto out;
        }
        /* THE HOME SOCKET IS WHERE CHA X LIVES, and it is the row's memory
         * node -- not the probe's socket.  On the cross-socket row the probe
         * runs on s1 and the snoop filter under test is an s0 box. */
        cfg.home_sock = cfg.rowd->mem_node;
        cfg.req_sock  = cfg.victim_pkg;
        if (!strcmp(cfg.ingress_side_s, "home"))     cfg.req_side = 0;
        else if (!strcmp(cfg.ingress_side_s, "req")) cfg.req_side = 1;
        else {
            fprintf(stderr, "REFUSED: --ingress-side %s (home|req)\n",
                    cfg.ingress_side_s);
            rc_exit = 1; goto out;
        }
        /* --cha-rel is a LIST, and same_set cannot share a run with the other
         * two: `diff` and `same` share ONE probe ring (set-half 0) and differ
         * only in where the pressure goes, while `same_set` puts the probe in
         * a band of sets -- a different ring, a different holder fill and a
         * different rung-0 baseline. */
        {
            char buf[64];
            snprintf(buf, sizeof buf, "%s", cfg.cha_rel_s);
            cfg.nrels = 0;
            for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
                int r = hi_sfb_rel_parse(tok);
                if (r < 0 || cfg.nrels >= HI_SFB_NREL) {
                    fprintf(stderr, "REFUSED: --cha-rel %s (a comma list of "
                            "diff|same|same_set)\n", cfg.cha_rel_s);
                    rc_exit = 1; goto out;
                }
                for (int i = 0; i < cfg.nrels; i++)
                    if (cfg.rels[i] == (hi_sfb_rel_t)r) {
                        fprintf(stderr, "REFUSED: --cha-rel lists %s twice\n",
                                tok);
                        rc_exit = 1; goto out;
                    }
                cfg.rels[cfg.nrels++] = (hi_sfb_rel_t)r;
            }
            if (cfg.nrels < 1) {
                fprintf(stderr, "REFUSED: --cha-rel is empty\n");
                rc_exit = 1; goto out;
            }
            for (int i = 0; i < cfg.nrels; i++)
                if (cfg.rels[i] == HI_SFB_REL_SAME_SET && cfg.nrels != 1) {
                    fprintf(stderr, "REFUSED: --cha-rel same_set must be alone "
                            "(ds §12: it puts the probe in a BAND of sets, so "
                            "its ring is a different set of lines from "
                            "same/diff's -- two rings in one process would be "
                            "two experiments)\n");
                    rc_exit = 1; goto out;
                }
        }
        /* The matrix's pruning rules, with the reason printed: a user who asks
         * for a cell that cannot exist is told which mechanism removed it. */
        for (int i = 0; i < cfg.nrels; i++) {
            const char *why = NULL;
            if (!hi_sfb_combo_ok(cfg.press_sf, cfg.press_own, cfg.press_site,
                                 cfg.rels[i], cfg.home_sock == 1, &why)) {
                fprintf(stderr, "REFUSED: %s.%s (site %s) x %s does not exist "
                        "on --row %s:\n  %s\n", HI_SFB_SF_NAMES[cfg.press_sf],
                        HI_SFB_OWN_NAMES[cfg.press_own],
                        HI_SFB_SITE_NAMES[cfg.press_site],
                        HI_SFB_REL_NAMES[cfg.rels[i]], cfg.row,
                        why ? why : "pruned");
                rc_exit = 1; goto out;
            }
        }
        /* WHO IS THE PROBE AND WHO IS THE PRESSURE.  @sfb_dev is "the PROBE
         * is the device's port 1" and comes from the row; @dev_press is "the
         * PRESSURE is the device's port 0" and comes from the axis.  v2 makes
         * them independent, and the combination that is new is
         * (!sfb_dev && dev_press) -- a HOST probe row with device pressure,
         * which needs a PORT-0-ONLY launch (ds §8.5 step 7). */
        cfg.sfb_dev   = cfg.rowd->sfb_dev;
        cfg.dev_hint  = cfg.rowd->sfb_dev_hint;
        /* v2.6 F2 (ablation ds §2.2): `--holder-cpus none` runs an sfb
         * DEVICE-probe row with NO holder pool, so the ring is never written
         * and every device read is served from memory instead of by snooping
         * an M holder.  It is a whole leg of the op removed, so it is spelled
         * out rather than reached by an empty list -- `--holder-cpus ""` stays
         * the parse error it always was.
         *
         * DECIDED HERE, at parse, and not where the cpu list is parsed: that
         * is after the --dry-run exit, and a flag whose whole job is to change
         * the construction is exactly what a dry run has to be able to refuse
         * without costing rig time.
         *
         * ONLY ON A DEVICE-PROBE ROW.  Every other l2f row's measurement IS
         * the forward from a holder's L2; take the holders away and G1 fails
         * on every cell while the CSV still carries the row's name. */
        cfg.holder_none = (cfg.holder_cpus
                           && strcmp(cfg.holder_cpus, "none") == 0);
        if (cfg.holder_none) {
            if (!cfg.sfb_dev) {
                fprintf(stderr, "REFUSED: --holder-cpus none is only for an "
                        "sfb DEVICE-probe row (--row %s is not one): every "
                        "other row's measurement is the forward from a "
                        "holder's L2, and without holders G1 fails on every "
                        "cell\n", cfg.row);
                rc_exit = 1; goto out;
            }
            /* The CSV column and the manifest key are the same string, and
             * `none` has to reach both: a reader seeing holder_cores = 0
             * cannot otherwise tell a deliberate F2 line from a parse that
             * quietly produced an empty pool (ablation ds §8). */
            cfg.holder_mode_s = "none";
        }
        /* THE MIXTURE IS A DEVICE PRESSURE **AND** A HOST ONE (mixture-line
         * ds §3.1).  @dev_press stays "port 0 is generating load", which is
         * true here, so every device prerequisite below -- the BAR, the map,
         * the M2/M3 evidence, the port-0-only launch -- applies unchanged;
         * @mix_press is what says the cold-read pool is running TOO, and it
         * is the only flag that has to be tested wherever the code assumes
         * "device pressure" means "the host pool is idle". */
        cfg.mix_press = (cfg.press_own == HI_SFB_OWN_MIX);
        cfg.dev_press = (cfg.press_own == HI_SFB_OWN_DEV || cfg.mix_press);
        cfg.dev_p0_only = (cfg.dev_press && !cfg.sfb_dev);
        /* ---- THE ARM LADDER, and it selects the LINE (mixture-resident ds
         * §2).  --mix-arm is the whole difference between the two mixture
         * constructions, so it is resolved before anything else consults
         * cfg.mixres. */
        if (cfg.mix_arm_s) {
            if (!cfg.mix_press) {
                fprintf(stderr, "REFUSED: --mix-arm needs --victim-owner mix: "
                        "the arms are three states of the DEVICE half of a "
                        "mixture cell (mixture-resident ds §3.3)\n");
                rc_exit = 1; goto out;
            }
            char abuf[64];
            snprintf(abuf, sizeof abuf, "%s", cfg.mix_arm_s);
            cfg.narms = 0;
            for (char *tok = strtok(abuf, ","); tok; tok = strtok(NULL, ",")) {
                int a = hi_sfb_mix_arm_parse(tok);
                if (a < 0 || cfg.narms >= HI_SFB_NARMS) {
                    fprintf(stderr, "REFUSED: --mix-arm %s (a comma list of "
                            "host_only|resident|nonres)\n", cfg.mix_arm_s);
                    rc_exit = 1; goto out;
                }
                for (int i = 0; i < cfg.narms; i++)
                    if (cfg.mix_arms[i] == (hi_sfb_mix_arm_t)a) {
                        fprintf(stderr, "REFUSED: --mix-arm lists %s twice\n",
                                tok);
                        rc_exit = 1; goto out;
                    }
                cfg.mix_arms[cfg.narms++] = (hi_sfb_mix_arm_t)a;
            }
            if (cfg.narms < 1) {
                fprintf(stderr, "REFUSED: --mix-arm is empty\n");
                rc_exit = 1; goto out;
            }
            /* THE BASELINE IS NOT OPTIONAL.  Every number this line reports is
             * an arm MINUS `host_only` at the same rung -- the bystander
             * delta, G-R3's host rate, c_dev's TOR reference.  A run without
             * it produces a CSV whose rows cannot be differenced against
             * anything taken in the same conditions, and the figure's
             * `alloc.host` line is NOT a substitute: the same GiB/s over
             * K = 512 sets instead of 1024 is twice the inserts per set
             * (mixture-resident ds §10 item 6). */
            int has_ref = 0;
            for (int i = 0; i < cfg.narms; i++)
                if (cfg.mix_arms[i] == HI_SFB_ARM_HOST_ONLY) has_ref = 1;
            if (!has_ref) {
                fprintf(stderr, "REFUSED: --mix-arm must include host_only: it "
                        "is the band's own baseline and every reading on this "
                        "line is an arm minus it at the same rung "
                        "(mixture-resident ds §3.3)\n");
                rc_exit = 1; goto out;
            }
            cfg.mixres = 1;
        }
        if (cfg.mix_press && !cfg.mixres) {
            cfg.mix_ratio = cfg.mix_ratio_cli;
            if (!(cfg.mix_ratio > 0.0) || !(cfg.mix_ratio < 1.0)) {
                fprintf(stderr, "REFUSED: --mix-ratio %g must be in (0, 1).  "
                        "r is the DEVICE's share of the delivered bytes; 0 is "
                        "the pure alloc.host line and 1 is the pure "
                        "alloc.dev line, and both have their own runners "
                        "(mixture-line ds §2)\n", cfg.mix_ratio);
                rc_exit = 1; goto out;
            }
            if (cfg.sfb_dev) {
                fprintf(stderr, "REFUSED: --victim-owner mix on a DEVICE probe "
                        "row: the mixture's device half is port 0 and the "
                        "probe would be port 1, which is a two-port cell this "
                        "line has never been calibrated for (mixture-line ds "
                        "§10 item 6 -- one row, one CHA, one bitstream)\n");
                rc_exit = 1; goto out;
            }
        } else if (cfg.mixres) {
            /* The resident line's device half is a RESIDENCY, not a byte
             * stream: it runs closed-loop, so its rate is a reading and r has
             * nothing to divide (mixture-resident ds §3.1). */
            if (cfg.mix_ratio_cli != HI_SFB_MIX_RATIO_DEFAULT) {
                fprintf(stderr, "REFUSED: --mix-ratio with --mix-arm.  The "
                        "resident line's device half runs closed-loop "
                        "(--arena-mode serialize): its rate is a MEASUREMENT, "
                        "so there is no byte ratio to command and the x axis "
                        "is the host pool's GiB/s alone (mixture-resident ds "
                        "§3.2)\n");
                rc_exit = 1; goto out;
            }
            if (cfg.sfb_dev) {
                fprintf(stderr, "REFUSED: --victim-owner mix on a DEVICE probe "
                        "row (mixture-resident ds §10 item 7)\n");
                rc_exit = 1; goto out;
            }
            cfg.mix_ratio = 0.0;      /* no r on this line: the column is empty */
        } else if (cfg.mix_ratio_cli != HI_SFB_MIX_RATIO_DEFAULT) {
            fprintf(stderr, "REFUSED: --mix-ratio names the split between two "
                    "generators and needs --victim-owner mix\n");
            rc_exit = 1; goto out;
        }
        if (cfg.dev_press && !cfg.rowd->sfb_press_holder && cfg.press_sf == HI_SFB_SF_FWD) {
            fprintf(stderr, "REFUSED: fwd.dev needs a PRESSURE HOLDER pool "
                    "(ds §3.3) and --row %s names none -- the device's reads "
                    "would find the arena clean and the snoop filter would "
                    "forward nothing\n", cfg.row);
            rc_exit = 1; goto out;
        }
        /* EITHER ROLE OF THE DEVICE NEEDS THE DEVICE'S PREREQUISITES.  It used
         * to be enough to check the row; a host row with port-0 pressure needs
         * the same BAR, the same map and the same M2 / M3 evidence. */
        if (cfg.sfb_dev || cfg.dev_press) {
            for (int i = 0; i < cfg.nrels; i++)
                if (cfg.rels[i] == HI_SFB_REL_SAME_SET) {
                    fprintf(stderr, "REFUSED: --cha-rel same_set on a device row: "
                            "ds §12's band sizes are not settled for the host rows "
                            "either (doc/opened_issues/ldir_sf_busy/same_set_blocked.md); "
                            "run diff / same first\n");
                    rc_exit = 1; goto out;
                }
            if (!cfg.m2_log || !cfg.m3_dir) {
                fprintf(stderr, "REFUSED: a cell that drives the device needs "
                        "--m2-log <path> and --m3-dir <dir> (ds §4.3 step 0 "
                        "(b)(c): the M2 smoke log and the M3 walker_probe run "
                        "this run relies on; recorded in the manifest, not "
                        "verified).  Latest known: "
                        "log/smoke/tgen_walk_shadow_20260823_091452.txt and "
                        "log/device_cha_set_walker/20260823_092110_m3\n");
                rc_exit = 1; goto out;
            }
        }
        /* The release: defaulted per cha_rel, and `victim` is REFUSED inside
         * the probe's own sets (ds §12 constraint 3) rather than silently
         * downgraded -- an unbounded alloc there fills the band to 25 ways in
         * microseconds and starts evicting the holder's lines, which is a
         * different experiment. */
        int req_rel = cfg.press_release_s
                    ? hi_sfb_release_parse(cfg.press_release_s) : -1;
        int want_rel = hi_sfb_release_for(cfg.press_sf, cfg.press_own,
                                          cfg.rels[0], req_rel);
        if (cfg.press_release_s) {
            int got = req_rel;
            if (got < 0) {
                fprintf(stderr, "REFUSED: --press-release %s "
                        "(victim|flush|cleanevict|assoc)\n",
                        cfg.press_release_s);
                rc_exit = 1; goto out;
            }
            if (cfg.press_sf != HI_SFB_SF_ALLOC) {
                fprintf(stderr, "REFUSED: --press-release applies to "
                        "--press-sf alloc only (a `fwd` pressure allocates "
                        "nothing, so it releases nothing)\n");
                rc_exit = 1; goto out;
            }
            if (cfg.rels[0] == HI_SFB_REL_SAME_SET
                && got == HI_SFB_REL_BY_VICTIM) {
                fprintf(stderr, "REFUSED: --press-release victim inside the "
                        "probe's own sets (ds §12 constraint 3): the band "
                        "fills to 25 ways in microseconds and the holder's "
                        "lines become the victims -- that is an eviction "
                        "experiment, and it has its own document "
                        "(sf_cliff_two_sided)\n");
                rc_exit = 1; goto out;
            }
            /* A release the cell cannot perform is refused BY NAME here, not
             * silently replaced: hi_sfb_release_for() answers with the cell's
             * own release, so a disagreement means the user asked for
             * something this generator does not do -- `flush` from the device,
             * which cannot CLFLUSH, or `cleanevict` from a host pool. */
            /* THE MIXTURE'S COLUMN IS THE HOST HALF'S, and it has its own
             * message: hi_sfb_release_for() answers -1 there, which the
             * generic message below would print as element -1 of the name
             * table. */
            if (cfg.mix_press && got != want_rel) {
                fprintf(stderr, "REFUSED: --press-release %s on alloc.mix.  "
                        "The column is the HOST half's release and it is "
                        "`victim` (mixture-line ds §7); the DEVICE half "
                        "releases by the DCOH's CleanEvict and is implied by "
                        "victim_owner = mix\n", cfg.press_release_s);
                rc_exit = 1; goto out;
            }
            if (got != want_rel) {
                fprintf(stderr, "REFUSED: --press-release %s on %s.%s x %s: "
                        "that cell releases by %s (a %s pressure cannot %s)\n",
                        HI_SFB_RELEASE_NAMES[got], HI_SFB_SF_NAMES[cfg.press_sf],
                        HI_SFB_OWN_NAMES[cfg.press_own],
                        HI_SFB_REL_NAMES[cfg.rels[0]],
                        HI_SFB_RELEASE_NAMES[want_rel],
                        HI_SFB_OWN_NAMES[cfg.press_own],
                        got == HI_SFB_REL_BY_FLUSH ? "CLFLUSH"
                        : got == HI_SFB_REL_BY_CLEANEVICT ? "send CleanEvict"
                        : got == HI_SFB_REL_BY_ASSOC
                          ? "run dcoh_set_assoc's ungated arena"
                        : "reach 25 ways with this arena");
                rc_exit = 1; goto out;
            }
            cfg.release = got;
        } else {
            cfg.release = want_rel;
        }
        if (cfg.release < 0 && cfg.mix_press) {
            /* hi_sfb_release_for() answered -1: the only way that happens on
             * a mixture cell is a --press-release the host half cannot do. */
            fprintf(stderr, "REFUSED: --press-release %s on alloc.mix.  The "
                    "column is the HOST half's release and it is `victim` "
                    "(mixture-line ds §7); the DEVICE half releases by the "
                    "DCOH's CleanEvict and is implied by victim_owner = mix\n",
                    cfg.press_release_s ? cfg.press_release_s : "(none)");
            rc_exit = 1; goto out;
        }
        /* THE DEVICE HALF'S RELEASE IS NOT THE COLUMN'S (mixture-line ds §7).
         * G14 divides CHA X's PRQ inserts by the device's op rate and asks
         * whether the ratio matches the release the line claims; on a mixture
         * cell the device half is the pure line's `cleanevict` generator
         * unchanged -- 8192 lines over the whole set-half, released by the
         * DCOH -- so that is what G14 must judge against.  ds §5.2's G-M4 is
         * exactly this test under another name. */
        cfg.dev_release = cfg.mix_press ? HI_SFB_REL_BY_CLEANEVICT
                                        : cfg.release;
        /* ---- PORT 0's HINT, now that the release is known (ds §3.4) -------
         * The three device cells do not share one intent, and two of them are
         * told apart by the release:
         *   fwd.dev              RdShared, FORCED -- see below
         *   alloc.dev(victim)    RdOwn by default (ds §11 item 1)
         *   alloc.dev(cleanevict) RdShared by default -- the row v1 ran
         * so this cannot be decided where --dev-hint is parsed. */
        {
            int v_hint = hi_sfb_hint_parse(cfg.dev_hint_s);
            int hint_given = 0;
            for (int i = 1; i + 1 < argc; i++)
                if (argv[i] && !strcmp(argv[i], "--dev-hint")) hint_given = 1;
            /* `fwd.dev` IS RdShared, AND IT IS NOT A CHOICE (ds §3.4, §8.5
             * step 7).  The cell's whole shape is "the device READS a line the
             * pressure holder is keeping M and the snoop filter forwards it":
             * RdOwn would take the line in E and INVALIDATE the holder, so the
             * next lap's holder write is an RFO against a device-owned line --
             * a different traffic mix, and one whose ceiling is the link's
             * rather than the holder's. */
            if (cfg.press_own == HI_SFB_OWN_DEV
                && cfg.press_sf == HI_SFB_SF_FWD) {
                if (hint_given && v_hint != HI_SFB_HINT_RDSHARED) {
                    fprintf(stderr, "REFUSED: --dev-hint %s on fwd.dev.  That "
                            "cell is RdShared by construction (ds §3.4): RdOwn "
                            "would invalidate the pressure holder's M copy "
                            "instead of being forwarded it, which is a "
                            "different cell.  The hint is an axis on `alloc` "
                            "only\n", cfg.dev_hint_s);
                    rc_exit = 1; goto out;
                }
                v_hint = HI_SFB_HINT_RDSHARED;
            }
            /* THE `cleanevict` CONTROL IS RdShared TOO, by DEFAULT rather than
             * by force.  It is the row v1 already ran and ds §4.4 reuses, and
             * extract_sfb.py stamps every reused v1 device row `press_hint =
             * RdShared` -- so a new control line taken under RdOwn would not
             * be comparable with the three lines it is pooled with.  RdOwn is
             * the default for `alloc.dev(victim)` ALONE (ds §11 item 1),
             * because there the E state IS the point: it mirrors what a host
             * cold read leaves, and it is the state sf_evict_ack priced.
             *
             * An explicit override is allowed and LOUD, not refused: unlike
             * fwd.dev's, this hint does not change the mechanism, only what
             * the line may be pooled with, and press_hint records which ran. */
            /* THE MIXTURE'S DEVICE HALF IS THE `cleanevict` CONTROL LINE
             * UNCHANGED (mixture-line ds §3.1), hint included: the additive
             * prediction interpolates that very line, so a mixture taken
             * under RdOwn would be predicted from a curve measured under
             * RdShared and the residual would carry the hint's difference. */
            if (cfg.press_own == HI_SFB_OWN_MIX && !cfg.mixres) {
                if (hint_given && v_hint != HI_SFB_HINT_RDSHARED)
                    fprintf(stderr, "[warn] --dev-hint %s on the mixture line: "
                            "its device half must be the pure alloc.dev "
                            "cleanevict line's generator unchanged, and that "
                            "line is RdShared (mixture-line ds §3.1).  The "
                            "additive prediction interpolates that curve, so "
                            "this line is not comparable with it\n",
                            cfg.dev_hint_s);
                else v_hint = HI_SFB_HINT_RDSHARED;
            } else if (cfg.press_own == HI_SFB_OWN_MIX) {
                /* THE RESIDENT LINE KEEPS THE HINT IT WAS GIVEN, and defaults
                 * to RdOwn rather than RdShared.  It has no additive
                 * prediction to stay comparable with -- it differences its own
                 * arms -- and the numbers its whole device side rests on
                 * (t_hit, t_cold, W = 4) were measured by dcoh_geometry under
                 * `owned`.  A silent RdShared here would interpolate
                 * dev_miss_frac between two times taken on the other hint. */
                if (!hint_given) v_hint = HI_SFB_HINT_RDOWN;
            }
            if (cfg.press_own == HI_SFB_OWN_DEV
                && cfg.press_sf == HI_SFB_SF_ALLOC
                && cfg.release == HI_SFB_REL_BY_CLEANEVICT) {
                if (!hint_given) v_hint = HI_SFB_HINT_RDSHARED;
                else if (v_hint != HI_SFB_HINT_RDSHARED)
                    fprintf(stderr, "[warn] --dev-hint %s on the alloc.dev "
                            "CleanEvict control: ds §3.4 gives that row "
                            "RdShared, and the v1 runs ds §4.4 pools it with "
                            "were RdShared.  This line is not comparable with "
                            "them; the CSV's press_hint column says so\n",
                            cfg.dev_hint_s);
            }
            cfg.press_hint = (cfg.press_own == HI_SFB_OWN_DEV
                              || cfg.press_own == HI_SFB_OWN_MIX)
                           ? (hi_sfb_hint_t)v_hint : HI_SFB_HINT_NONE;
            cfg.dev_hint_tgen = (v_hint == HI_SFB_HINT_RDOWN)
                              ? TGEN_HINT_RD_OWNED : TGEN_HINT_RD_SHARED;
        }
        /* The PMON passes. */
        {
            /* v2 accepted 1..5 in a 32-byte buffer; the v2.3 census (ds
             * 2026-08-25 update §5) runs up to 35 passes and a Block B list is
             * eleven of them, so both bounds move.  An old command line parses
             * to the same list byte for byte, which is what gate U9 needs. */
            char buf[256];
            snprintf(buf, sizeof buf, "%s", cfg.pmon_passes_s);
            cfg.npasses = 0;
            for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
                int q = atoi(tok);
                if (q < 1 || q > HI_SFB_MAX_PASSES
                    || cfg.npasses >= HI_SFB_MAX_PASSES) {
                    fprintf(stderr, "REFUSED: --pmon-passes %s (a comma list "
                            "of 1..%d, at most %d entries)\n",
                            cfg.pmon_passes_s, HI_SFB_MAX_PASSES,
                            HI_SFB_MAX_PASSES);
                    rc_exit = 1; goto out;
                }
                /* A NUMBER IN RANGE IS NOT A PASS.  The upper bound is the
                 * array size, but the pass -> group map has holes: 5 has no
                 * group of its own (it re-aims pass 1's at the other queue),
                 * 50 is unused because pass 14 IS the RRQ TOR group, and
                 * everything above 87 is spare.  A hole reaches the cell loop
                 * as group < 0 and is SKIPPED THERE IN SILENCE -- so a `48`
                 * typed as `88` would produce a full run of cells that counted
                 * nothing, with no warning anywhere.  Refuse it at parse. */
                if (q != 5 && sfb_pass_group(&cfg, q) < 0) {
                    fprintf(stderr, "REFUSED: --pmon-passes %s -- pass %d has "
                            "no counter group (the map has holes: 5 reuses "
                            "pass 1's group, 50 is pass 14, and there is "
                            "nothing above 87)\n", cfg.pmon_passes_s, q);
                    rc_exit = 1; goto out;
                }
                cfg.passes[cfg.npasses++] = q;
            }
            if (!cfg.npasses) {
                fprintf(stderr, "REFUSED: --pmon-passes is empty\n");
                rc_exit = 1; goto out;
            }
            /* ---- the census passes' PRECONDITIONS (ds §5, §9 rule 7) ------
             * Each of these is refused rather than silently producing a
             * plausible number, which is the failure mode all three share.
             *
             * 29-34 carry a TOR opcode filter.  That filter matches RRQ
             * entries and NOT PRQ ones, and on counter 3 it manufactures a hit
             * (project_tor_inserts_prq_non_iosf) -- so on the requester side
             * the pass would report an opcode breakdown of traffic it cannot
             * see.  They are legal only on the HOME side of a cross-socket
             * row, which is where the device's reads arrive over UPI.
             *
             * 6 and 7 filter FILTER0 onto a core.  The uncore guide's list of
             * Core-ID values for non-iA sources is missing from the document
             * (Table 2-75's sentence ends in a colon), so there is no way to
             * aim a tid at the device -- a device probe row would filter onto
             * whatever core id 0 happens to mean and report its traffic.
             *
             * 8 filters onto a PRESSURE core, so it needs a pressure pool -- that check
             * cannot run here because --pressure-cpus is not parsed until after
             * the row defaults are applied, so it sits beside the parse. */
            for (int i = 0; i < cfg.npasses; i++) {
                const int q = cfg.passes[i];
                if (q >= 29 && q <= 34
                    && !(cfg.home_sock != cfg.req_sock && !cfg.req_side)) {
                    fprintf(stderr, "REFUSED: --pmon-passes names pass %d, "
                            "which programs a TOR opcode filter.  That filter "
                            "only matches RRQ entries, so it is valid on the "
                            "HOME side of a cross-socket row and nowhere else "
                            "-- this row is %s, --ingress-side %s\n",
                            q,
                            cfg.home_sock != cfg.req_sock ? "cross-socket"
                                                          : "same-socket",
                            cfg.ingress_side_s);
                    rc_exit = 1; goto out;
                }
                if ((q == 6 || q == 7) && cfg.sfb_dev) {
                    fprintf(stderr, "REFUSED: --pmon-passes names pass %d, "
                            "which filters CHA FILTER0 onto the PROBE's core "
                            "-- but on this row the probe is the CXL device, "
                            "and the uncore guide publishes no Core-ID for a "
                            "non-iA source (Table 2-75 p84 is truncated).  Use "
                            "pass 12 for the class-average split instead\n", q);
                    rc_exit = 1; goto out;
                }
            }
            /* PASS 5 IS ADDED BY THE LINE, NOT BY THE OPERATOR, and that is
             * deliberate.  Whether a line needs it is decided by two facts the
             * probe already knows -- which queue the probe arrives on and
             * which the pressure does -- so making it a flag would only create
             * a way to run these lines blind again, which is exactly what
             * host_20260823_2142 did for 23 minutes.  A pass 5 that is not
             * needed is refused for the same reason: it would program a second
             * copy of pass 1.
             *
             * It goes immediately AFTER pass 1 so both insert counts are
             * published before passes 2, 3 and 4 divide by them. */
            int wq5 = hi_sfb_witness_q(cfg.press_sf, cfg.press_own,
                                       cfg.press_site,
                                       (hi_sfb_q_t)sfb_queue(&cfg));
            int has5 = 0, at1 = -1;
            for (int i = 0; i < cfg.npasses; i++) {
                if (cfg.passes[i] == 5) has5 = 1;
                if (cfg.passes[i] == 1) at1 = i;
            }
            if (wq5 < 0 && has5) {
                fprintf(stderr, "REFUSED: --pmon-passes names pass 5, but on "
                        "this line the pressure already arrives on the queue "
                        "pass 1 counts (%s), so pass 5 would be a second copy "
                        "of pass 1\n", SFB_Q_NAMES[sfb_queue(&cfg)]);
                rc_exit = 1; goto out;
            }
            if (wq5 >= 0 && !has5) {
                if (at1 < 0 || cfg.npasses >= HI_SFB_MAX_PASSES) {
                    fprintf(stderr, "REFUSED: this line needs pass 5 (the "
                            "pressure arrives on %s, the probe on %s) and it "
                            "cannot be added to --pmon-passes %s -- pass 1 "
                            "must be in the list and there must be room\n",
                            SFB_Q_NAMES[wq5], SFB_Q_NAMES[sfb_queue(&cfg)],
                            cfg.pmon_passes_s);
                    rc_exit = 1; goto out;
                }
                for (int i = cfg.npasses; i > at1 + 1; i--)
                    cfg.passes[i] = cfg.passes[i - 1];
                cfg.passes[at1 + 1] = 5;
                cfg.npasses++;
                has5 = 1;
            }
            env.plan_has_pass5 = has5;
            if (wq5 >= 0) {
                char pl[256]; int off = 0;
                for (int i = 0; i < cfg.npasses; i++)
                    off += snprintf(pl + off, sizeof pl - (size_t)off, "%s%d",
                                    i ? "," : "", cfg.passes[i]);
                cfg.pmon_passes_s = strdup(pl);
            }
        }
        /* ---- device_tracked_driver (ds 2026-08-25 §3.3, §3.4) ------------ */
        if (cfg.arena_port != 0 && cfg.arena_port != 1) {
            fprintf(stderr, "REFUSED: --arena-port %d (0 or 1)\n", cfg.arena_port);
            rc_exit = 1; goto out;
        }
        if (strcmp(cfg.arena_mode_s, "pressure") == 0)       cfg.arena_serialize = 0;
        else if (strcmp(cfg.arena_mode_s, "serialize") == 0) cfg.arena_serialize = 1;
        else {
            fprintf(stderr, "REFUSED: --arena-mode %s (pressure | serialize)\n", cfg.arena_mode_s);
            rc_exit = 1; goto out;
        }
        if (cfg.arena_port == 1 && cfg.sfb_dev) {
            fprintf(stderr, "REFUSED: --arena-port 1 on a device probe row: port 1 "
                    "is the probe's ring there (ds 2026-08-25-device-tracked-driver §3.3)\n");
            rc_exit = 1; goto out;
        }
        if ((cfg.arena_port != 0 || cfg.arena_serialize) && !cfg.dev_press) {
            fprintf(stderr, "REFUSED: --arena-port / --arena-mode need a device "
                    "pressure (--victim-owner dev)\n");
            rc_exit = 1; goto out;
        }
        if (cfg.poke_us < 0) {
            fprintf(stderr, "REFUSED: --poke-us %d\n", cfg.poke_us);
            rc_exit = 1; goto out;
        }
        if (cfg.poke_us > 0 && cfg.mix_press) {
            fprintf(stderr, "REFUSED: --poke-us on the mixture line: the poke "
                    "thread stores to the DEVICE arena, whose lines the host "
                    "pool is also reading here -- the witness and the "
                    "pressure would be the same traffic\n");
            rc_exit = 1; goto out;
        }
        if (cfg.poke_us > 0 && !cfg.dev_press) {
            fprintf(stderr, "REFUSED: --poke-us needs a device pressure "
                    "(--victim-owner dev): the pokes go to the device's arena\n");
            rc_exit = 1; goto out;
        }
        if (cfg.arena_band_bits < 0) {
            fprintf(stderr, "REFUSED: --arena-band-bits %d (a set-index mask, "
                    "or 0 for every bit)\n", cfg.arena_band_bits);
            rc_exit = 1; goto out;
        }
        if (cfg.arena_band_bits && !cfg.arena_band_k) {
            fprintf(stderr, "REFUSED: --arena-band-bits needs --arena-band-k: "
                    "it constrains which bits that band may vary over\n");
            rc_exit = 1; goto out;
        }
        if (cfg.poke_us > 0 && cfg.poke_cpu < 0) {
            fprintf(stderr, "REFUSED: --poke-us needs --poke-cpu (a core in no "
                    "other role; sfb_intraC leaves 62 and 63 free)\n");
            rc_exit = 1; goto out;
        }
        /* ds §12 constraint 2 needs K to be a power of two, and the band's
         * ring must divide into blocks the probe's cursor can count. */
        if (cfg.rels[0] == HI_SFB_REL_SAME_SET
            && (cfg.same_set_k < 1
                || (cfg.same_set_k & (cfg.same_set_k - 1)))) {
            fprintf(stderr, "REFUSED: --same-set-k must be a power of two\n");
            rc_exit = 1; goto out;
        }
        if (cfg.ring_block < 1 || cfg.ring_lines < cfg.ring_block
            || cfg.ring_lines % cfg.ring_block) {
            fprintf(stderr, "REFUSED: --ring-lines must be a non-zero multiple "
                    "of --ring-block (got %d / %d)\n", cfg.ring_lines,
                    cfg.ring_block);
            rc_exit = 1; goto out;
        }
        /* THE CURSOR IS COUNTED, so a sample must not straddle a block
         * boundary: the probe publishes block = consumed / ring_block after
         * each sample, and with hops not dividing the block the published
         * cursor would jump past a block the holder has not swept. */
        if (cfg.ring_block % cfg.hops) {
            fprintf(stderr, "REFUSED: --hops (%d) must divide --ring-block "
                    "(%d): the probe's cursor is counted in hops, so a sample "
                    "that straddles a block boundary would skip a block the "
                    "holder pool has not swept yet\n", cfg.hops,
                    cfg.ring_block);
            rc_exit = 1; goto out;
        }
        if (!cfg.walk_map) {
            fprintf(stderr, "REFUSED: --walk-map is required on an sfb_* row: "
                    "the address lists are enumerated from the MEASURED "
                    "PA->CHA map (ds §3.1), and there is no default worth "
                    "guessing\n");
            rc_exit = 1; goto out;
        }
        /* The pressure's cpus follow --press-site (ds §3.7): the requester
         * stays on the home socket, the HOLDER moves. */
        if (cfg.press_site == HI_SFB_SITE_XSOCK) {
            if (!cfg.rowd->sfb_pair_xsock && !cfg.rowd->sfb_pool_xsock) {
                fprintf(stderr, "REFUSED: --press-site xsock on --row %s: this "
                        "row's v1 orientation is retired (ds §3.7 v2.1) and its "
                        "xsock lines are archived as interC_v1 -- there is "
                        "nothing left for a remote-site pressure to measure "
                        "here\n", cfg.row);
                rc_exit = 1; goto out;
            }
            if (!cfg.pair_cpus)     cfg.pair_cpus     = cfg.rowd->sfb_pair_xsock;
            if (!cfg.pressure_cpus) cfg.pressure_cpus = cfg.rowd->sfb_pool_xsock;
        } else {
            if (!cfg.pair_cpus)     cfg.pair_cpus     = cfg.rowd->pair_cpus;
            if (!cfg.pressure_cpus) cfg.pressure_cpus = cfg.rowd->press_cpus;
        }
        if (cfg.hammer_cpu < 0) cfg.hammer_cpu = cfg.rowd->sfb_hammer_cpu;
        /* ONE generator per run: `fwd` is the pair pool (its consumer's read
         * of a line the pair-holder just wrote IS an SF hit plus a forward),
         * `alloc` is the cold-read pool (its read MISSES and inserts).
         * Starting both would put two kinds of traffic in one x axis. */
        if (cfg.press_sf == HI_SFB_SF_FWD) cfg.pressure_cpus = NULL;
        else if (cfg.pin_ways == 0)        cfg.pair_cpus     = NULL;
        else                               cfg.pressure_cpus = NULL;
        /* A DEVICE PRESSURE HAS NO HOST GENERATOR AT ALL (ds §3.4).  What it
         * may have is a PRESSURE HOLDER: `fwd.dev`'s arena must be M in front
         * of port 0 or the device's reads miss instead of hitting, and that
         * pool sits on the cores the host pressure would have used -- the two
         * never run in the same cell. */
        if (cfg.dev_press) {
            /* ...EXCEPT A MIXTURE, WHOSE WHOLE POINT IS THAT BOTH RUN (
             * mixture-line ds §3.1).  The rule above -- one generator per run
             * -- exists so two kinds of traffic never share one x axis; here
             * the two ARE the x axis, in a fixed and recorded proportion, and
             * the CSV carries each half's commanded and achieved rate
             * separately so the reader never has to guess the split. */
            if (!cfg.mix_press) cfg.pressure_cpus = NULL;
            /* ...EXCEPT THE PIN POOL (ds §14.3).  It is the pair pool on the
             * row's own consumer / pair-holder cpus, and it runs BESIDE the
             * device rather than instead of it: the device supplies N_dev
             * lines per set and this pool supplies P.  Nulling its cpus here
             * -- the rule for every other device line, where a host generator
             * would be a second kind of traffic in one x axis -- would leave
             * v2.1 with no way to hold the ways at all. */
            if (cfg.pin_ways == 0) cfg.pair_cpus = NULL;
            if (cfg.press_sf == HI_SFB_SF_FWD) {
                if (!cfg.press_holder_cpus_s)
                    cfg.press_holder_cpus_s = cfg.rowd->sfb_press_holder;
                cfg.nphcpu = parse_cpulist(cfg.press_holder_cpus_s, cfg.phcpu,
                                            HI_MAX_CPUS);
                if (cfg.nphcpu < 1) {
                    fprintf(stderr, "REFUSED: fwd.dev's pressure holder pool "
                            "is empty (--row %s says \"%s\")\n", cfg.row,
                            cfg.press_holder_cpus_s ? cfg.press_holder_cpus_s
                                                    : "(none)");
                    rc_exit = 1; goto out;
                }
            }
            /* WHO POLLS PORT 0's CURSOR.  On a device probe row the ONE poller
             * thread already reads both ports' BSTAT counters, so there is
             * nothing to place; on a host row port 0 has no poller of its own
             * and the row names a core for it (ds §3.7, "port 0 轮询"). */
            if (cfg.dev_p0_only) {
                cfg.p0_poll_cpu = cfg.rowd->sfb_p0_poll_cpu;
                if (cfg.p0_poll_cpu < 0) {
                    fprintf(stderr, "REFUSED: --row %s has device pressure but "
                            "names no port-0 poller core (ds §3.7)\n", cfg.row);
                    rc_exit = 1; goto out;
                }
            }
        }
        cfg.sfb_b = parse_size(cfg.sfb_bytes);
        if (!cfg.sfb_b || cfg.sfb_b % HI_HP) {
            fprintf(stderr, "REFUSED: --sfb-bytes must be a non-zero multiple "
                    "of 2 MiB\n");
            rc_exit = 1; goto out;
        }
        /* THE ARENA'S SIZE IS THE GENERATOR'S, AND FOR THE DEVICE IT IS ALSO
         * THE CELL'S (ds §3.1's yield table).  A host `fwd` pool needs two
         * buffers per pair; a host `alloc` pool needs a working set far larger
         * than the pool cores' caches or it stops missing.  The device's two
         * `alloc` arenas are the difference between the two cells:
         *
         *   victim      2^11 lines inside a K = 32 band = 64 per set.  Over
         *               the 25 ways, so every insert victimises; and 2048 is
         *               UNDER the DCOH's 4096 lines, so the DCOH does not
         *               release anything itself and the entry taken is the
         *               device's own.
         *   cleanevict  2^13 over the whole set-half = 8 per set.  Far under
         *               25 ways, so the SF never victimises; over 4096, so the
         *               DCOH CleanEvicts every lap.  That is the control.
         *
         * --arena-lines overrides, for the smoke that has to try another K. */
        if (cfg.arena_lines_cli > 0) {
            cfg.arena_lines_want = cfg.arena_lines_cli;
        } else if (cfg.dev_press) {
            /* THE MIXTURE'S DEVICE HALF IS THE CONTROL LINE'S ARENA (mixture-
             * line ds §3.1): 2^13 over the whole set-half, 8 lines per set,
             * released by the DCOH.  Its @release column says `victim` -- the
             * HOST half's -- so the test below must be on @dev_release, not
             * on it, or a mixture would silently get the 2048-line band. */
            cfg.arena_lines_want =
                (cfg.press_sf == HI_SFB_SF_ALLOC
                 && cfg.dev_release == HI_SFB_REL_BY_VICTIM) ? 2048 : 8192;
        } else {
            cfg.arena_lines_want = (cfg.press_sf == HI_SFB_SF_FWD)
                                 ? 16384 : 65536;
        }
        if (cfg.dev_press && cfg.press_sf == HI_SFB_SF_ALLOC
            && cfg.dev_release == HI_SFB_REL_BY_VICTIM && cfg.arena_band_k == 0)
            cfg.arena_band_k = 32;                      /* ds §11 item 2 */
        /* THE HOST HALF'S ARENA, and it is the pure alloc.host line's to the
         * line (mixture-line ds §3.1): 65536 enumerated lines over the whole
         * set-half, 64 to a set, which is already over the 25 ways -- so the
         * host pool victimises on every insert exactly as it does alone, and
         * the construction changes only WHOSE entry goes. */
        if (cfg.mix_press) cfg.mix_host_lines = 65536;
        /* ---- THE RESIDENT LINE'S TWO ARENAS (mixture-resident ds §3.1) ----
         * The host pool keeps the pure line's DENSITY, 64 lines per set, but
         * over the band's K sets instead of the half's 1024.  64 > 25 ways is
         * what makes every insert victimise, and that is the property the
         * generator is copied for -- not its absolute line count.  A run that
         * kept 65536 here would put 128 lines in each of 512 sets: still
         * victimising, but at twice the pure line's per-set density, and the
         * `host_only` arm would then be a third generator nothing else on the
         * figure has measured.
         *
         * The `nonres` family is the resident one x --mix-nonres-mult, over
         * the SAME band -- so it is the same sets, the same host arena, and
         * the only thing that changes is lines per bucket. */
        if (cfg.mixres) {
            cfg.mix_host_lines = (long)HI_SFB_ALLOC_LINES_PER_SET
                               * cfg.arena_band_k;
            cfg.arena_lines_nr = cfg.arena_lines_want
                               * (long)cfg.mix_nonres_mult;
        }
        /* ---- WHAT A MIXTURE CELL IS NOT (mixture-line ds §3.1, §10 item 6).
         * Every knob below belongs to a construction whose device half is a
         * DIFFERENT generator from the pure `cleanevict` line the additive
         * prediction interpolates.  Silently accepting one would produce a
         * clean CSV whose residual is the difference between two arenas
         * rather than the price of an owner crossing. */
        if (cfg.mixres) {
            /* ---- WHAT THE RESIDENT LINE REQUIRES, and every one of them is
             * the v1 line's refusal turned around (mixture-resident ds §-1's
             * four conditions, restated in §3.1).  v1 forbade the band
             * because its device half had to stay the pure `cleanevict`
             * generator for an additive prediction to interpolate; this line
             * has no prediction to interpolate -- it differences its own arms
             * -- and the band is the only way the family FITS. */
            if (!cfg.arena_band_k || !cfg.arena_band_bits) {
                fprintf(stderr, "REFUSED: --mix-arm needs --arena-band-k with "
                        "--arena-band-bits (2045 on this machine).  A DCOH "
                        "bucket is PA[6] + PA[8..16] and a host snoop-filter "
                        "set is PA[16:6], so an unconstrained band folds two "
                        "sets into one bucket and the family is over W = %d "
                        "before it is touched -- which is exactly how the v1 "
                        "mixture line spent a campaign on a device that was "
                        "thrashing (mixture-line ds §-1)\n",
                        HI_SFB_N_DEV_MAX);
                rc_exit = 1; goto out;
            }
            if (!cfg.arena_serialize) {
                fprintf(stderr, "REFUSED: --mix-arm needs --arena-mode "
                        "serialize.  Under TGEN_MODE_PRESSURE the device's "
                        "rate is the cap it was given, hit or miss alike, so "
                        "t_op is not a latency and dev_miss_frac -- this "
                        "line's only witness to the back-invalidation rate -- "
                        "cannot be computed at all (mixture-resident ds "
                        "§3.1, §5.1)\n");
                rc_exit = 1; goto out;
            }
            if (cfg.pin_ways > 0) {
                fprintf(stderr, "REFUSED: --pin-ways with --mix-arm: the pin "
                        "pool is a THIRD host stream on CHA X, and this line's "
                        "host half is the cold-read pool (mixture-resident ds "
                        "§3.1)\n");
                rc_exit = 1; goto out;
            }
            if (cfg.mix_nonres_mult < 2) {
                fprintf(stderr, "REFUSED: --mix-nonres-mult %d: the nonres "
                        "arm's family must be at least twice the resident "
                        "one's or it does not thrash, and then the negative "
                        "control is a second copy of the main arm\n",
                        cfg.mix_nonres_mult);
                rc_exit = 1; goto out;
            }
            if (!(cfg.t_cold_ns > cfg.t_hit_ns) || !(cfg.t_hit_ns > 0.0)) {
                fprintf(stderr, "REFUSED: --t-hit-ns %.1f / --t-cold-ns %.1f "
                        "must be ordered hit < cold (they are geometry.json's "
                        "measured times, and dev_miss_frac interpolates "
                        "between them)\n", cfg.t_hit_ns, cfg.t_cold_ns);
                rc_exit = 1; goto out;
            }
            /* --clst IS ALLOWED HERE, and that is not an oversight.  v1
             * refuses it because its device half is TGEN_MODE_PRESSURE and
             * fpga_spec §4.12's interlock silently runs such a cell with 0
             * device ops; `serialize` has been measured to compose with the
             * trace ring (mixture_pressure ds §3.3), which is why this line
             * can carry the one counter that sees a back-invalidation
             * directly. */
        } else if (cfg.mix_press) {
            if (cfg.arena_band_k) {
                fprintf(stderr, "REFUSED: --arena-band-k on the mixture line. "
                        " Both halves must land on the WHOLE set-half (ds "
                        "§3.1): the host pool's 65536 lines cover all 1024 "
                        "sets, and a device family packed into a band would "
                        "share sets with only 32 of them -- most of the "
                        "device's inserts could then never take a host "
                        "entry, which is the crossing this line prices\n");
                rc_exit = 1; goto out;
            }
            if (cfg.pin_ways > 0) {
                fprintf(stderr, "REFUSED: --pin-ways is v2.1's pin "
                        "construction and does not compose with the mixture "
                        "line: the pin pool is a THIRD host stream on CHA X, "
                        "and the additive prediction has terms for two\n");
                rc_exit = 1; goto out;
            }
            if (cfg.arena_lines_cli > 0 && cfg.arena_lines_cli != 8192)
                fprintf(stderr, "[warn] --arena-lines %ld on the mixture line: "
                        "the pure alloc.dev cleanevict line the additive "
                        "prediction interpolates has 8192, and this one does "
                        "not -- the residual will carry the difference\n",
                        cfg.arena_lines_cli);
            if (cfg.clst) {
                fprintf(stderr, "REFUSED: --clst on the mixture line.  Its "
                        "device half is TGEN_MODE_PRESSURE, and fpga_spec "
                        "§4.12's interlock refuses every PRESSURE launch "
                        "while the trace ring runs -- the cell then completes "
                        "SILENTLY with 0 device ops and clean host zeros "
                        "(ds §9 item 4)\n");
                rc_exit = 1; goto out;
            }
        }
        /* `assoc` IS A LADDER, so neither of its two shape knobs has a
         * default worth guessing (dcoh_set_assoc ds §3.2).  The arena size IS
         * the axis -- one invocation is one rung of k -- and the band must be
         * the EXACT set (K = 1) or the family spans several SF sets and N*
         * stops being one set's capacity.  Both are refused by name rather
         * than defaulted: a run that silently took k = 13 and K = 32 would
         * produce a perfectly clean CSV answering a different question. */
        if (cfg.release == HI_SFB_REL_BY_ASSOC) {
            if (cfg.arena_band_k == 0) cfg.arena_band_k = 1;
            if (cfg.arena_band_k != 1) {
                fprintf(stderr, "REFUSED: --press-release assoc needs "
                        "--arena-band-k 1 (got %d).  Its family must be ONE "
                        "host SF set -- same CHA, same PA[16:6] -- because N* "
                        "is that set's capacity in the DCOH; a wider band "
                        "would measure several DCOH sets at once "
                        "(dcoh_set_assoc ds §3.2)\n", cfg.arena_band_k);
                rc_exit = 1; goto out;
            }
            if (cfg.arena_lines_cli <= 0) {
                fprintf(stderr, "REFUSED: --press-release assoc needs an "
                        "explicit --arena-lines 2^k (k = 0..m_full).  The "
                        "arena size IS the experiment's axis (dcoh_set_assoc "
                        "ds §3.2) and one invocation is one rung of it, so "
                        "there is no default that would not be a silently "
                        "different cell\n");
                rc_exit = 1; goto out;
            }
        }
        if (cfg.arena_band_k
            && (cfg.arena_band_k < 1
                || (cfg.arena_band_k & (cfg.arena_band_k - 1)))) {
            fprintf(stderr, "REFUSED: --arena-band-k must be a power of two "
                    "(got %d)\n", cfg.arena_band_k);
            rc_exit = 1; goto out;
        }
        if (cfg.arena_band_k && !cfg.dev_press) {
            fprintf(stderr, "REFUSED: --arena-band-k packs a WALKER FAMILY "
                    "into K sets and applies to --victim-owner dev only; a "
                    "host pool's arena is enumerated, and its band is "
                    "--same-set-k (ds §12)\n");
            rc_exit = 1; goto out;
        }
        /* ---- v2.1's PIN CONSTRUCTION, checked at PARSE (ds §14.6) --------
         * Everything the construction stands on is arithmetic over four
         * numbers -- P, N_dev, K and the 25 ways -- and all four are known
         * here, before a page is allocated.  So a wrong one must be refused
         * with the operator's own words printed back, not discovered from a
         * CSV that came out perfectly clean while answering another
         * question. */
        {
            char why[320];
            if (hi_sfb_pin_check((hi_sfb_release_t)cfg.release, cfg.pin_ways,
                                 cfg.arena_lines_want, cfg.arena_band_k,
                                 why, sizeof why) != 0) {
                fprintf(stderr, "REFUSED: %s\n", why);
                rc_exit = 1; goto out;
            }
        }
        if (cfg.pin_ways > 0) {
            if (!cfg.dev_press || cfg.press_sf != HI_SFB_SF_ALLOC) {
                fprintf(stderr, "REFUSED: --pin-ways is v2.1's device "
                        "construction and needs --victim-owner dev "
                        "--press-sf alloc (ds §14.3): the pool exists to hold "
                        "the ways the DEVICE cannot, so with no device "
                        "pressure it is only a second host stream on CHA X\n");
                rc_exit = 1; goto out;
            }
            if (cfg.pin_gib_s < 0.0) {
                fprintf(stderr, "REFUSED: --pin-ways %d needs --pin-gib-s.  "
                        "The pin pool's RATE is what keeps its entries younger "
                        "than the device's, so it decides whether the victim "
                        "is the device's at all -- ds §14.5 step 3 MEASURES "
                        "it, there is no default worth guessing.  "
                        "--pin-gib-s 0 is legal and means the pool is spawned "
                        "but parked (the static-pin point of that smoke)\n",
                        cfg.pin_ways);
                rc_exit = 1; goto out;
            }
        } else if (cfg.pin_gib_s >= 0.0) {
            fprintf(stderr, "REFUSED: --pin-gib-s without --pin-ways names a "
                    "rate for a pool that does not exist\n");
            rc_exit = 1; goto out;
        }
        /* The device arena's cursor quantum.  Only `fwd.dev` publishes one,
         * and its arena must divide into whole blocks or the pressure holder's
         * lead window would straddle the wrap. */
        cfg.arena_block = HI_SFB_ARENA_BLOCK;
        if (cfg.dev_press && cfg.press_sf == HI_SFB_SF_FWD
            && (cfg.arena_lines_want % (long)cfg.arena_block)) {
            fprintf(stderr, "REFUSED: fwd.dev's arena (%ld lines) is not a "
                    "multiple of the cursor block (%llu)\n",
                    cfg.arena_lines_want,
                    (unsigned long long)cfg.arena_block);
            rc_exit = 1; goto out;
        }
        /* The interferer is retired here for the same reason it is on the
         * ldir rows: the third party IS the pressure. */
        if (cfg.groups && strcmp(cfg.groups, "none") != 0) {
            fprintf(stderr, "REFUSED: --row %s retires the interferer; "
                    "--groups must be none\n", cfg.row);
            rc_exit = 1; goto out;
        }
        cfg.groups = "none";
        /* NEITHER the single-pass extent NOR the unrel region exists on these
         * rows: the probe walks a LIST ring and the interferer is retired.
         * Both are still allocated (the code below is shared), so they are
         * pinned to one block each -- a 5 GiB extent nobody reads would eat
         * the hugepages the address lists need. */
        if (!cfg.extent_bytes)        cfg.extent_bytes        = "2M";
        if (!cfg.interf_region_bytes) cfg.interf_region_bytes = "2M";
    } else if (cfg.calib_only || cfg.walk_map) {
        fprintf(stderr, "REFUSED: --calib-only / --walk-map are sfb_* options "
                "and --row %s is not one\n", cfg.row);
        rc_exit = 1; goto out;
    }
    /* ---- the GDir rows (ds 2026-08-21 §2.2, §2.3) ----------------------- */
    if (cfg.gdir) {
        if (!strcmp(cfg.press_mode_s, "shared"))     cfg.press_shared = 1;
        else if (!strcmp(cfg.press_mode_s, "unrel")) cfg.press_shared = 0;
        else {
            fprintf(stderr, "REFUSED: --press-mode %s (unrel|shared)\n",
                    cfg.press_mode_s);
            rc_exit = 1;
            goto out;
        }
        if (!strcmp(cfg.press_op_s, "wr"))      cfg.press_wr = 1;
        else if (!strcmp(cfg.press_op_s, "rd")) cfg.press_wr = 0;
        else {
            fprintf(stderr, "REFUSED: --press-op %s (rd|wr)\n", cfg.press_op_s);
            rc_exit = 1;
            goto out;
        }
        /* `none` is F2's (ablation ds §2.2) and it is set by --holder-cpus,
         * not by --holder-mode; it reaches this variable because the CSV
         * column and the manifest key read it, and one string is better than
         * a print-time special case.  Everything else here is unchanged. */
        if (strcmp(cfg.holder_mode_s, "off") != 0
            && !(cfg.holder_none && strcmp(cfg.holder_mode_s, "none") == 0)) {
            fprintf(stderr,
                "REFUSED: --holder-mode %s is not implemented.\n"
                "  `stale` (dir=A with no live copy) is designed but has no\n"
                "  WITNESS yet: nothing in the artifact would prove the\n"
                "  construction worked, and an unwitnessed `stale` cell is\n"
                "  indistinguishable from a plain cold read that got slower.\n"
                "  ds 2026-08-21 §11.1 says build the witness first.\n",
                cfg.holder_mode_s);
            rc_exit = 1;
            goto out;
        }
        if (cfg.victim_cpu < 0)  cfg.victim_cpu   = cfg.rowd->probe_cpu;
        if (!cfg.pressure_cpus)  cfg.pressure_cpus = cfg.rowd->press_cpus;
        /* The interferer is RETIRED on these rows (ds §1): the third party is
         * the pressure pool itself.  A group other than `none` would start a
         * second pool on the far socket and quietly re-introduce exactly the
         * fixed-rate third party this experiment exists to replace. */
        if (cfg.groups && strcmp(cfg.groups, "none") != 0) {
            fprintf(stderr, "REFUSED: --row %s takes --groups none only "
                    "(the interferer is retired; ds 2026-08-21 §1)\n", cfg.row);
            rc_exit = 1;
            goto out;
        }
        cfg.groups = "none";
        if (cfg.press_shared && cfg.wa_blocks < 1) {
            fprintf(stderr, "REFUSED: --press-mode shared needs --wa-blocks "
                    ">= 1 (the lead window would contain the block the probe "
                    "is inside)\n");
            rc_exit = 1;
            goto out;
        }
    } else if (!cfg.ldir
               && (strcmp(cfg.press_mode_s, "unrel") != 0
                   || strcmp(cfg.press_op_s, "rd") != 0
                   /* `none` here is F2's, set by --holder-cpus rather than by
                    * --holder-mode (ablation ds §2.2); this guard is about
                    * gdir/ldir options arriving on a row that has none. */
                   || (strcmp(cfg.holder_mode_s, "off") != 0
                       && !(cfg.holder_none
                            && strcmp(cfg.holder_mode_s, "none") == 0))
                   || cfg.cover_cpu >= 0)) {
        fprintf(stderr, "REFUSED: --press-mode / --press-op / --holder-mode / "
                "--cover-cpu are gdir_* / ldir_* options and --row %s is "
                "neither\n", cfg.row);
        rc_exit = 1;
        goto out;
    }
    if (strcmp(cfg.cha_group, "tor_drd") == 0) {
        cfg.cha_gid = BW_PMON_TOR_DRD;
    } else if (strcmp(cfg.cha_group, "snoop") == 0) {
        cfg.cha_gid = BW_PMON_SNOOP;
    } else {
        fprintf(stderr, "REFUSED: --cha-group %s (tor_drd|snoop)\n",
                cfg.cha_group);
        rc_exit = 1;
        goto out;
    }
    if (!cfg.extent_bytes)
        cfg.extent_bytes = cfg.l2f ? "5G" : "3G";
    if (!cfg.interf_region_bytes)
        cfg.interf_region_bytes = cfg.l2f ? "256M" : "1G";
    cfg.extent_b        = parse_size(cfg.extent_bytes);
    cfg.ring_b          = parse_size(cfg.ring_bytes);
    cfg.interf_region_b = parse_size(cfg.interf_region_bytes);
    cfg.pressure_ws_b   = parse_size(cfg.pressure_ws_bytes);
    cfg.chunk_b         = parse_size(cfg.chunk_bytes);
    if (!cfg.extent_b || !cfg.ring_b || !cfg.interf_region_b
        || !cfg.pressure_ws_b || !cfg.chunk_b) {
        fprintf(stderr, "REFUSED: cannot parse a size option\n");
        rc_exit = 1;
        goto out;
    }
    /* The extent gate REFUSES anything below one block, not just a
     * non-multiple: hi_chain_build() with bytes == 0 gives nblocks == 0,
     * leaves its cursor at 0 and writes to address 0.  bytes == 0 satisfies
     * the documented "multiple of HI_BLOCK_BYTES" precondition, so the caller
     * is the only place that can stop it. */
    if (cfg.extent_b < HI_BLOCK_BYTES || cfg.extent_b % HI_BLOCK_BYTES != 0) {
        fprintf(stderr, "REFUSED: --extent-bytes must be a non-zero multiple "
                "of %llu B (the 2 MiB block); got %llu\n",
                (unsigned long long)HI_BLOCK_BYTES,
                (unsigned long long)cfg.extent_b);
        rc_exit = 1;
        goto out;
    }
    cfg.extent_blocks = cfg.extent_b / HI_BLOCK_BYTES;
    cfg.ring_slots    = cfg.ring_b / 8;
    if (cfg.ring_b < (8ULL << 20)
        || (cfg.ring_slots & (cfg.ring_slots - 1)) != 0) {
        fprintf(stderr, "REFUSED: --ring-bytes must be >= 8 MiB with a "
                "power-of-two slot count (the affine ring permutation needs "
                "n = 2^k)\n");
        rc_exit = 1;
        goto out;
    }
    if (cfg.chunk_b % (4 * HI_LINE) != 0
        || cfg.pressure_ws_b % cfg.chunk_b != 0) {
        fprintf(stderr, "REFUSED: --pressure-ws-bytes must be a multiple of "
                "--chunk-bytes, and --chunk-bytes a multiple of 256 B\n");
        rc_exit = 1;
        goto out;
    }
    /* --hops >= 16 is a READ-probe rule: a single isolated load hides behind
     * the rdtscp/fence frame, so the chase has to be long enough for the
     * per-hop latency to land on the critical path (plat_ops.h).  A WRITE
     * probe has the opposite constraint -- one sample IS one store + MFENCE,
     * and the MFENCE is what makes it measurable -- so --probe-op write sets
     * hops to 1 and this floor does not apply to it (E8a). */
    if ((cfg.hops < 16 && !cfg.probe_write) || cfg.min_samples <= 0) {
        fprintf(stderr, "REFUSED: --hops >= 16 (unless --probe-op write) and "
                        "--min-samples >= 1\n");
        rc_exit = 1;
        goto out;
    }
    if (cfg.reps <= 0 || cfg.solo_s <= 0.0 || cfg.recovery_s <= 0.0
        || cfg.window_s < 0.1 || cfg.warmup_s < 0.0) {
        fprintf(stderr, "REFUSED: --reps >= 1, --solo-s and --recovery-s > 0, "
                "--sample-window-s >= 0.1, --warmup-s >= 0\n");
        rc_exit = 1;
        goto out;
    }
    if (cfg.interf_threads < 1 || cfg.interf_threads > HI_MAX_CPUS) {
        fprintf(stderr, "REFUSED: --interf-threads in [1, %d]\n", HI_MAX_CPUS);
        rc_exit = 1;
        goto out;
    }
    if (cfg.wa_blocks < 1) {
        fprintf(stderr, "REFUSED: --wa-blocks >= 1 (the ahead window "
                "(cur, cur+Wa] is empty for Wa = 0)\n");
        rc_exit = 1;
        goto out;
    }
    if (!cfg.groups)
        cfg.groups = cfg.l2f ? "none,unrel_rd,unrel_wr,inwin_rd,inwin_wr"
                             : "none,unrel_rd,unrel_wr,behind_rd,behind_wr,"
                               "ahead_rd,ahead_wr";
    cfg.groups_mask = parse_groups(cfg.groups);
    if (!cfg.groups_mask) {
        fprintf(stderr, "REFUSED: --groups names an unknown group (valid: "
                "none,unrel_rd,unrel_wr,behind_rd,behind_wr,ahead_rd,"
                "ahead_wr)\n");
        rc_exit = 1;
        goto out;
    }
    /* hi_window_pick_behind() treats wb == 0 as an EMPTY window (ds §2:
     * [cur-Wb, cur-1] is empty for Wb = 0), so a behind_* cell would run with
     * an interferer that does nothing and still write a plausible row. */
    if (cfg.wb_blocks < 1
        && (cfg.groups_mask & ((1u << HI_G_BEHIND_RD)
                               | (1u << HI_G_BEHIND_WR)
                               | (1u << HI_G_BEHIND_FLUSH_RD)
                               | (1u << HI_G_BEHIND_FLUSH_WR)))) {
        fprintf(stderr, "REFUSED: --wb-blocks >= 1 is required when a behind_* "
                "group is selected (Wb = 0 makes the behind window empty, so "
                "the interferer would touch nothing)\n");
        rc_exit = 1;
        goto out;
    }
    /* Same trap as --wb-blocks, on the other side of cur: hi_window_pick_inwin()
     * treats W_in == 0 as an EMPTY window, so an inwin_* cell would run a pool
     * that draws nothing, records interf_achieved = 0 and still writes a
     * plausible row under an `inwin` label. */
    if (cfg.w_in_blocks < 1
        && (cfg.groups_mask & ((1u << HI_G_INWIN_RD)
                               | (1u << HI_G_INWIN_WR)
                               | (1u << HI_G_INWIN_FLUSH_RD)
                               | (1u << HI_G_INWIN_FLUSH_WR)))) {
        fprintf(stderr, "REFUSED: --w-in-blocks >= 1 is required when an "
                "inwin_* group is selected (W_in = 0 makes the in-window "
                "empty, so the interferer would touch nothing)\n");
        rc_exit = 1;
        goto out;
    }
    /* A path1 v3 row runs the ahead shape as its HOLDER POOL, on every cell.
     * Selecting ahead_* as an interference GROUP on top of that would put two
     * ahead pools on one extent, racing each other's stripes for the same
     * lines, and the cell would still write a plausible row. */
    if (cfg.l2f
        && (cfg.groups_mask & ((1u << HI_G_AHEAD_RD) | (1u << HI_G_AHEAD_WR)))) {
        fprintf(stderr, "REFUSED: --row %s already runs an ahead_wr sweep as "
                "its holder pool (ds §3.1); ahead_* cannot also be an "
                "interference group on that row\n", cfg.row);
        rc_exit = 1;
        goto out;
    }
    /* --row is validated above, so the mid rung is resolvable here.  It is
     * echoed into the manifest and the config print below, so the
     * row-dependence is never a surprise in a run directory. */
    if (!cfg.victim_targets) {
        /* AN sfb `alloc` LINE HAS ITS OWN LADDER, and it is 30x lower than the
         * row's.  The row's ladder (0..80 GiB/s) is a FORWARDING ladder: the
         * `fwd` pair pool reaches 11.6 GiB/s of forwards through one CHA.  A
         * COLD-READ pool aimed at one CHA tops out far below that -- measured
         * 2026-08-22, log/ldir_sf_busy/host_20260822_2329: 2.60 GiB/s, flat
         * from rung 5 to rung 80 to unpaced, because one CHA's path to the
         * memory controller saturates (the same run measured 9.85 rejects per
         * accepted insert there, 99.9 % of them SF-victim).
         *
         * With the row's ladder, SEVEN of the nine rungs are the same
         * measurement at the ceiling, and `unpaced` additionally runs the
         * construction past what the holder pool can sustain (holder-late on
         * 100 % of its cells, against 0 % at every paced rung).  This ladder
         * spends the cells where the curve actually moves.
         *
         * ds §3.5 says NOT to limit the `alloc` rungs, and this does not: the
         * top rung is the ceiling, reached and recorded.  What it drops is six
         * duplicates of it. */
        /* A DEVICE ladder is in Mop/s, a host one in GiB/s (ds §4.1), and v2
         * thickens the device ladder's low end: the `victim` cell pays a link
         * round trip on every insert, so its ceiling is expected below the
         * `cleanevict` control's and the rungs have to resolve it. */
        /* THE MIXTURE'S LADDER IS THE HOST LINE'S (mixture-line ds §4.1), and
         * that is its whole point: the host half then lands on rungs the pure
         * `alloc.host` line already measured, so the additive prediction's
         * host term never has to extrapolate.  The device half is solved from
         * each rung and r, so it needs no ladder of its own. */
        cfg.victim_targets = (cfg.sfb && cfg.mix_press)
                           ? "0 0.25 0.5 1 1.5 2 2.5"               /* GiB/s */
                           : (cfg.sfb && cfg.dev_press)
                           ? "0 10 25 50 100 150 200 300 unpaced"  /* Mop/s */
                           : (cfg.sfb && cfg.press_sf == HI_SFB_SF_ALLOC)
                           ? "0 0.25 0.5 1 1.5 2 2.5"
                           : cfg.rowd->victim_targets;
        victim_targets_from_row = 1;
    }
    cfg.nitgt = parse_targets(cfg.interf_targets, cfg.itgt, HI_MAX_TARGETS);
    cfg.nvtgt = parse_targets(cfg.victim_targets, cfg.vtgt, HI_MAX_TARGETS);
    if (cfg.nitgt <= 0 || cfg.nvtgt <= 0) {
        fprintf(stderr, "REFUSED: cannot parse --interf-targets / "
                "--victim-targets (garbage, or more than %d rungs)\n",
                HI_MAX_TARGETS);
        rc_exit = 1;
        goto out;
    }
    /* THE MIXTURE LINE HAS NO UNPACED RUNG (mixture-line ds §4.1).  r is a
     * ratio between two COMMANDED rates; an unpaced half runs at whatever
     * ceiling it finds, so the cell's mixture would be whatever the machine
     * decided rather than the one the ladder asked for -- and G-M2 would fail
     * every such cell for a reason that is the command line's. */
    if (cfg.mix_press)
        for (int i = 0; i < cfg.nvtgt; i++)
            if (cfg.vtgt[i] < 0.0) {
                fprintf(stderr, "REFUSED: --victim-targets contains an unpaced "
                        "rung and the mixture line has no meaning for one: r "
                        "is a ratio between two COMMANDED rates (ds §4.1)\n");
                rc_exit = 1;
                goto out;
            }
    /* A 0 rung on the INTERFERER side would plan a paced cell that starts a
     * pool, leaves it parked and records interf_achieved = 0 under an
     * unrel_ or behind_ label -- a `none` cell wearing another group's name,
     * which nothing downstream can tell apart.  (A 0 rung on the VICTIM side
     * is legitimate: it is "pressure parked".) */
    for (int i = 0; i < cfg.nitgt; i++) {
        if (cfg.itgt[i] == 0.0) {
            fprintf(stderr, "REFUSED: --interf-targets contains a 0 rung; a "
                    "paced group at 0 GiB/s is a `none` cell under another "
                    "group's name. Use --groups none for that.\n");
            rc_exit = 1;
            goto out;
        }
    }
    cfg.seed = (uint64_t)cfg.seed_cli;

    /* Extent budget (ds §3): the single-pass chain must outlast the window. */
    double budget_ns = cfg.l2f ? HI_BUDGET_LINE_NS_L2F : HI_BUDGET_LINE_NS;
    double need_b = (cfg.warmup_s + cfg.window_s) / (budget_ns * 1e-9)
                    * (double)HI_LINE * HI_BUDGET_SLACK;
    /* THE BUDGET GATE IS ABOUT RUNNING OUT OF CHAIN, and an sfb ring cannot:
     * it WRAPS (hi_chain_build_list), so the window always ends on the clock.
     * What that row has to watch instead is the holder keeping up across the
     * wrap, which is gate G2 and is judged per cell. */
    if (!cfg.sfb && (double)cfg.extent_b < need_b) {
        fprintf(stderr, "REFUSED: extent too small (need %.2f GiB); grow "
                "--extent-bytes or shrink the window\n",
                need_b / (double)(1ULL << 30));
        rc_exit = 1;
        goto out;
    }

    /* ---- the plan ------------------------------------------------------- */
    cells = calloc(HI_MAX_CELLS, sizeof(*cells));
    if (!cells) {
        fprintf(stderr, "REFUSED: out of memory\n");
        rc_exit = 1;
        goto out;
    }
    if (cfg.sfb) {
        /* The sfb expansion is its own (hi_sfb_plan): rep -> rung -> pass ->
         * cha_rel, with cha_rel INNERMOST so `same` and `diff` land trial by
         * trial.  hi_plan_cells()'s order is a frozen data contract for the
         * h_, p1_, gdir_ and ldir_ rows and is left untouched. */
        sfb_cells = calloc(HI_MAX_CELLS, sizeof(*sfb_cells));
        if (!sfb_cells) {
            fprintf(stderr, "REFUSED: out of memory\n");
            rc_exit = 1;
            goto out;
        }
        /* ~1.3 MB; heap rather than a static because a run that is not an sfb
         * row must not carry it, and a --dry-run never gets here. A NULL is
         * survivable -- report.txt loses its table, raw/pmon_passes.csv does
         * not -- so it is not a refusal. */
        env.summ = calloc(1, sizeof(*env.summ));
        if (!env.summ)
            fprintf(stderr, "[warn] no memory for the per-pass report table; "
                    "raw/pmon_passes.csv still gets every reading\n");
        hi_sfb_plan_cfg_t sp;
        memset(&sp, 0, sizeof(sp));
        sp.rungs   = cfg.vtgt;   sp.nrungs  = cfg.nvtgt;
        sp.rels    = cfg.rels;   sp.nrels   = cfg.nrels;
        sp.passes  = cfg.passes; sp.npasses = cfg.npasses;
        sp.reps    = cfg.reps;
        sp.pass34_ends_only = !cfg.pass34_all;
        /* The arm ladder, INSIDE the rung (mixture-resident ds §4.2).  0 arms
         * on every other line, and the planner then expands exactly as it
         * always did. */
        sp.arms    = cfg.narms > 0 ? cfg.mix_arms : NULL;
        sp.narms   = cfg.narms;
        n_sfb = hi_sfb_plan(&sp, sfb_cells, HI_MAX_CELLS);
        if (n_sfb < 0) {
            fprintf(stderr, "REFUSED: the sfb plan needs more than %d cells\n",
                    HI_MAX_CELLS);
            rc_exit = 1;
            goto out;
        }
        ncells = n_sfb;
    }
    {
        hi_plan_cfg_t pcfg;
        memset(&pcfg, 0, sizeof(pcfg));
        pcfg.groups_mask    = cfg.groups_mask;
        pcfg.victim_targets = cfg.vtgt;
        pcfg.nvictim        = cfg.nvtgt;
        pcfg.interf_targets = cfg.itgt;
        pcfg.ninterf        = cfg.nitgt;
        pcfg.reps           = cfg.reps;
        pcfg.press_ops      = cfg.press_ops;
        pcfg.npress_ops     = cfg.ldir ? cfg.npress_ops : 0;
        if (!cfg.sfb) ncells = hi_plan_cells(&pcfg, cells, HI_MAX_CELLS);
    }
    if (ncells < 0) {
        fprintf(stderr, "REFUSED: the plan needs more than %d cells\n",
                HI_MAX_CELLS);
        rc_exit = 1;
        goto out;
    }

    plat_report_say(ctx->rep,
        "[cfg] row=%s memory=%s extent=%llu MiB (%llu blocks) ring=%llu MiB "
        "unrel=%llu MiB\n",
        cfg.row,
        cfg.rowd->home_label,
        (unsigned long long)(cfg.extent_b >> 20),
        (unsigned long long)cfg.extent_blocks,
        (unsigned long long)(cfg.ring_b >> 20),
        (unsigned long long)(cfg.interf_region_b >> 20));
    plat_report_say(ctx->rep,
        "[cfg] wb=%d wa=%d w_in=%d hops=%d min_samples=%d interf_threads=%d "
        "solo=%.2fs warmup=%.2fs window=%.2fs recovery=%.2fs seed=%llu "
        "strict=%d cha_group=%s\n",
        cfg.wb_blocks, cfg.wa_blocks, cfg.w_in_blocks, cfg.hops, cfg.min_samples,
        cfg.interf_threads, cfg.solo_s, cfg.warmup_s, cfg.window_s,
        cfg.recovery_s, (unsigned long long)cfg.seed, cfg.strict,
        cfg.cha_group);
    plat_report_say(ctx->rep,
        "[cfg] victim_targets=\"%s\"%s interf_targets=\"%s\"\n",
        cfg.victim_targets, victim_targets_from_row ? " (default for this row)"
                                                    : "", cfg.interf_targets);
    /* Into the manifest before the --dry-run early return, so a dry run also
     * records what the row-dependent default resolved to. */
    plat_report_kv(ctx->rep, "victim_targets_resolved", "%s", cfg.victim_targets);
    plat_report_kv(ctx->rep, "interf_targets_resolved", "%s", cfg.interf_targets);
    /* BOTH pairs, always.  *_pkg is what --row asks for; *_pkg_actual is
     * where the threads really ran.  They are equal on every row run with its
     * own command line, and a reader who sees them differ knows the topology
     * is the CLI's, not the row name's. */
    plat_report_kv_int(ctx->rep, "victim_pkg", cfg.victim_pkg);
    plat_report_kv_int(ctx->rep, "interf_pkg", cfg.interf_pkg);
    plat_report_kv_int(ctx->rep, "victim_pkg_actual", cfg.victim_pkg_actual);
    plat_report_kv_int(ctx->rep, "interf_pkg_actual", cfg.interf_pkg_actual);
    plat_report_kv_int(ctx->rep, "mem_node_from_row", cfg.rowd->mem_node);
    /* The sample sink stores what hi_dist() hands plat_dist_*: RAW TSC TICKS
     * for a whole @hops-hop chase, not ns.  Without this key a reader of
     * raw_data/samples.txt has no way to reach ns except by back-solving the
     * ratio out of the CSV's own p50, which makes every check of that p50
     * circular.  One double here makes the artifact self-contained:
     *   ns_per_hop = ticks / tsc_per_ns / hops,  hops is in the record label. */
    plat_report_kv(ctx->rep, "tsc_per_ns", "%.9f", host_timer_tsc_per_ns());
    plat_report_kv_int(ctx->rep, "wb_blocks", cfg.wb_blocks);
    plat_report_kv_int(ctx->rep, "wa_blocks", cfg.wa_blocks);
    plat_report_kv_int(ctx->rep, "w_in_blocks", cfg.w_in_blocks);
    /* BEFORE the --dry-run early return, unlike the rest of the run-level
     * keys: which CSV schema this row emits, and which pressure mode it
     * resolved to, are decided at parse time and are exactly what a dry run
     * exists to show.  plat_report_kv_int REPLACES a key (plat_report.c:
     * kv_set), so the real run's later copy is not a duplicate. */
    plat_report_kv_int(ctx->rep, "schema_version",
                       cfg.sfb                ? HI_SCHEMA5_VERSION
                     : (cfg.gdir || cfg.ldir) ? HI_SCHEMA3_VERSION
                                              : HI_SCHEMA_VERSION);
    plat_report_kv(ctx->rep, "press_mode",  "%s", cfg.press_mode_s);
    plat_report_kv(ctx->rep, "press_op",    "%s", cfg.press_op_s);
    plat_report_kv(ctx->rep, "holder_mode", "%s", cfg.holder_mode_s);
    /* E8a.  probe_op says what the TIMED unit was; g1_judged says whether the
     * forward witness means anything on this run (it cannot on a write). */
    plat_report_kv(ctx->rep, "probe_op", "%s", cfg.probe_op_s);
    plat_report_kv_bool(ctx->rep, "probe_write", cfg.probe_write);
    plat_report_kv(ctx->rep, "probe_store_off", "%d", (int)HI_STORE_OFF);
    /* v2's axis, HERE and not only in the sfb block below, for the same
     * reason schema_version is: it is decided at parse time, a dry run is
     * exactly the thing that has to show it, and plat_report_kv REPLACES a
     * key, so the real run's later copy is not a duplicate. */
    if (cfg.sfb) {
        plat_report_kv(ctx->rep, "victim_owner", "%s",
                       HI_SFB_OWN_NAMES[cfg.press_own]);
        plat_report_kv(ctx->rep, "press_site", "%s",
                       HI_SFB_SITE_NAMES[cfg.press_site]);
        plat_report_kv(ctx->rep, "press_hint", "%s",
                       cfg.press_hint != HI_SFB_HINT_NONE
                           ? HI_SFB_HINT_NAMES[cfg.press_hint] : "");
        plat_report_kv(ctx->rep, "campaign_kind", "%s",
                       cfg.campaign_quick ? "quick" : "normal");
        plat_report_kv_int(ctx->rep, "arena_band_k", cfg.arena_band_k);
        plat_report_kv_int(ctx->rep, "arena_lines_want",
                           (long long)cfg.arena_lines_want);
        plat_report_kv_int(ctx->rep, "same_set_band", cfg.same_set_band);
        if (cfg.num_of_slices > 0)
            plat_report_kv_int(ctx->rep, "num_of_slices", cfg.num_of_slices);
        plat_report_kv(ctx->rep, "press_release", "%s",
                       cfg.release >= 0 ? HI_SFB_RELEASE_NAMES[cfg.release]
                                        : "none");
    }
    plat_report_kv_bool(ctx->rep, "gdir_row", cfg.gdir != 0);
    /* ldir rows (ds 2026-08-21-ldir §7's manifest list), BEFORE the dry-run
     * return so a dry run records the resolved values too.  press_mode /
     * press_op / holder_mode above already carry the resolved strings. */
    plat_report_kv_bool(ctx->rep, "ldir_row", cfg.ldir != 0);
    if (cfg.ldir) {
        plat_report_kv(ctx->rep, "press_ops_resolved", "%s", cfg.press_op_s);
        plat_report_kv_int(ctx->rep, "probe_cpu", cfg.victim_cpu);
        plat_report_kv_int(ctx->rep, "cover_cpu",
                           cfg.press_shared ? cfg.cover_cpu : -1);
        plat_report_kv_dbl(ctx->rep, "gate_cover_order_tol",
                           HI_COVER_ORDER_TOL);
        plat_report_kv(ctx->rep, "device_shared", "not run (plan D4)");
    }
    if (cfg.sfb)
        plat_report_say(ctx->rep,
            "[sfb] press=%s.%s cha_rel=%s ring=%d lines x %d/block (%.0f KiB) "
            "arena=%ld lines scan_pool=%llu MiB map=%s hammer_cpu=%d "
            "ingress_side=%s%s\n",
            HI_SFB_SF_NAMES[cfg.press_sf], HI_SFB_OWN_NAMES[cfg.press_own],
            cfg.cha_rel_s, cfg.ring_lines, cfg.ring_block,
            (double)cfg.ring_lines * (double)HI_LINE / 1024.0,
            cfg.arena_lines_want,
            (unsigned long long)(cfg.sfb_b >> 20), cfg.walk_map,
            cfg.hammer_cpu, cfg.ingress_side_s,
            cfg.rels[0] == HI_SFB_REL_SAME_SET ? " (same_set band)" : "");
    else
    plat_report_say(ctx->rep,
        "[budget] extent %.2f GiB >= need %.2f GiB "
        "((warmup+window) / %.0f ns per line x 64 B x %.1f)\n",
        (double)cfg.extent_b / (double)(1ULL << 30),
        need_b / (double)(1ULL << 30), budget_ns, HI_BUDGET_SLACK);
    /* PASS 8's PRECONDITION.  It sits here, and not with the other --pmon-
     * passes checks, because the pressure pool is a ROW DEFAULT that is not
     * resolved until well after the flag parse -- and it sits BEFORE the
     * dry-run return so that planning a campaign catches it, which is the
     * point at which an operator can still change the pass list.
     * The pass filters CHA FILTER0 onto the first pressure core; with no pool
     * there is no core to aim at, and running it unfiltered would silently
     * publish a second copy of pass 1 under pass 8's name. */
    for (int i = 0; cfg.sfb && i < cfg.npasses; i++)
        if (cfg.passes[i] == 8 && !cfg.pressure_cpus) {
            fprintf(stderr, "REFUSED: --pmon-passes names pass 8, which "
                    "filters CHA FILTER0 onto a PRESSURE core, but this line "
                    "has no pressure pool (a `fwd` line's pressure is the "
                    "pair-holder pool, not --pressure-cpus)\n");
            rc_exit = 1;
            goto out;
        }
    if (cfg.sfb) print_sfb_plan(ctx, &cfg, sfb_cells, n_sfb);
    else         print_plan(ctx, &cfg, cells, ncells);

    if (ctx->dry_run) {
        plat_report_say(ctx->rep, "[dry-run] no allocation, no hdm_discover, "
                        "no threads, no counters\n");
        plat_report_csv_header(ctx->rep,
                               cfg.sfb              ? SFB_CSV_HEADER(&cfg)
                             : (cfg.gdir || cfg.ldir) ? HI_CSV3_HEADER
                                                      : HI_CSV_HEADER);
        free(cells);
        free(sfb_cells);
        free(env.summ);
        return exp_finish(ctx);
    }

    /* ---- resource-level checks: these need the machine ------------------- */
    if (!ctx->out_dir) {
        fprintf(stderr, "REFUSED: --out-dir is required (the run-artifact "
                "contract)\n");
        rc_exit = 1;
        goto out;
    }
    if (cfg.victim_cpu < 0) {
        fprintf(stderr, "REFUSED: --victim-cpu is required\n");
        rc_exit = 1;
        goto out;
    }
    if (cfg.pressure_cpus) {
        cfg.npcpu = parse_cpulist(cfg.pressure_cpus, cfg.pcpu, HI_MAX_CPUS);
        if (cfg.npcpu < 0) {
            fprintf(stderr, "REFUSED: cannot parse --pressure-cpus\n");
            rc_exit = 1;
            goto out;
        }
    }
    if (cfg.interf_cpus) {
        cfg.nicpu = parse_cpulist(cfg.interf_cpus, cfg.icpu, HI_MAX_CPUS);
        if (cfg.nicpu < 0) {
            fprintf(stderr, "REFUSED: cannot parse --interf-cpus\n");
            rc_exit = 1;
            goto out;
        }
    }
    /* ---- path1 v3 placement (ds §2) ------------------------------------- */
    if (cfg.l2f) {
        /* F2's `none` was decided at parse (see --row's block above), so the
         * only thing left here is the ordinary cpu list. */
        cfg.nhcpu = cfg.holder_none
                  ? 0 : parse_cpulist(cfg.holder_cpus, cfg.hcpu, HI_MAX_CPUS);
        if (!cfg.holder_none && cfg.nhcpu < 1) {
            fprintf(stderr, "REFUSED: cannot parse --holder-cpus \"%s\" "
                    "(--row %s needs a holder pool)\n",
                    cfg.holder_cpus ? cfg.holder_cpus : "", cfg.row);
            rc_exit = 1;
            goto out;
        }
        /* "consumers/holders".  ONE slash, both halves non-empty and of
         * EQUAL length: a pair is a consumer and the holder that feeds it,
         * and a mismatched pair of lists would silently drop the tail of the
         * longer one -- the pool would then deliver a fraction of the
         * commanded rate under the commanded label. */
        /* An sfb row with --press-sf alloc has no pair pool at all, so it has
         * no --pair-cpus to parse; every other l2f row must have one. */
        if (cfg.pair_cpus) {
            const char *slash = strchr(cfg.pair_cpus, '/');
            char cbuf[512];
            if (!slash || strchr(slash + 1, '/')) {
                fprintf(stderr, "REFUSED: --pair-cpus must be exactly "
                        "\"consumers/holders\", e.g. \"37-44/45-52\"; got "
                        "\"%s\"\n", cfg.pair_cpus ? cfg.pair_cpus : "");
                rc_exit = 1;
                goto out;
            }
            size_t n = (size_t)(slash - cfg.pair_cpus);
            if (n >= sizeof(cbuf)) n = sizeof(cbuf) - 1;
            memcpy(cbuf, cfg.pair_cpus, n);
            cbuf[n] = '\0';
            cfg.nccpu = parse_cpulist(cbuf,      cfg.ccpu, HI_MAX_CPUS);
            cfg.nqcpu = parse_cpulist(slash + 1, cfg.qcpu, HI_MAX_CPUS);
            if (cfg.nccpu < 1 || cfg.nqcpu < 1 || cfg.nccpu != cfg.nqcpu) {
                fprintf(stderr, "REFUSED: --pair-cpus \"%s\" gives %d "
                        "consumers and %d pair-holders; they must be equal "
                        "and non-empty\n", cfg.pair_cpus, cfg.nccpu,
                        cfg.nqcpu);
                rc_exit = 1;
                goto out;
            }
        } else if (!cfg.sfb || (cfg.press_sf != HI_SFB_SF_ALLOC && !cfg.dev_press)) {
            fprintf(stderr, "REFUSED: --pair-cpus is required on --row %s\n",
                    cfg.row);
            rc_exit = 1;
            goto out;
        }
        /* v2.1: the PIN POOL IS THE PAIR POOL (ds §14.3), placed on the same
         * consumer / pair-holder cpus the row's `*.host` pressure uses.  An
         * `alloc.dev` line normally has no pair pool at all, so the branch
         * above lets --pair-cpus be absent there -- with --pin-ways it is
         * required again, and it is required HERE because this is where the
         * two lists become numbers. */
        if (cfg.pin_ways > 0 && (cfg.nccpu < 1 || cfg.nqcpu < 1)) {
            fprintf(stderr, "REFUSED: --pin-ways %d needs --pair-cpus "
                    "\"consumers/holders\" (the pin pool IS the pair pool, "
                    "ds §14.3); --row %s resolved %d consumers and %d "
                    "pair-holders\n", cfg.pin_ways, cfg.row, cfg.nccpu,
                    cfg.nqcpu);
            rc_exit = 1;
            goto out;
        }
        /* ds §2: the per-holder pending footprint must fit one L2.  It is
         * Wa blocks striped over nhcpu holders, and 512 KiB is this part's
         * whole L2 -- above it the lines spill to LLC and the row measures an
         * LLC hit while every other gate still passes.
         *
         * AN sfb BLOCK IS NOT 2 MiB.  It is --ring-block ENTRIES of the ring
         * (1024 lines = 64 KiB by default), so the same formula over the same
         * Wa gives a footprint 32x smaller -- computing it from HI_BLOCK_BYTES
         * would report 2 MiB per holder for a pool that holds 128 KiB and
         * would refuse a configuration that fits easily. */
        /* F2 has no holders, so there is no share and nothing to divide by;
         * the L2 cap below is a statement about a pool that does not exist. */
        cfg.holder_share_kib = cfg.nhcpu <= 0 ? 0.0
            : cfg.sfb
            ? (double)cfg.wa_blocks * (double)cfg.ring_block
              * (double)HI_LINE / 1024.0 / (double)cfg.nhcpu
            : (double)cfg.wa_blocks * (double)(HI_BLOCK_BYTES >> 10)
              / (double)cfg.nhcpu;
        if (cfg.holder_share_kib > 512.0) {
            fprintf(stderr, "REFUSED: %d holders x Wa=%d blocks leaves "
                    "%.1f KiB pending per holder, over the 512 KiB L2 cap "
                    "(ds §2). Add holders or drop --wa-blocks.\n",
                    cfg.nhcpu, cfg.wa_blocks, cfg.holder_share_kib);
            rc_exit = 1;
            goto out;
        }
        /* The streaming pressure pool and the pair pool are two answers to
         * one question (what is on the x axis), and running both would put
         * two different kinds of bandwidth into one column. */
        /* An sfb row with --press-sf alloc drives its pressure with the
         * COLD-READ pool on purpose: `alloc` is defined as a lookup that
         * MISSES and inserts, which is what a cold read is.  The two
         * generators still may not run together -- that is what the
         * pair_cpus / pressure_cpus reset above guarantees -- so the check
         * here is that exactly one of them was selected. */
        if (cfg.npcpu > 0 && !(cfg.sfb && cfg.press_sf == HI_SFB_SF_ALLOC)) {
            fprintf(stderr, "REFUSED: --row %s drives its pressure with "
                    "--pair-cpus (forwarding bandwidth, ds §3.4); "
                    "--pressure-cpus is the cold-memory generator and the two "
                    "cannot share the x axis\n", cfg.row);
            rc_exit = 1;
            goto out;
        }
        if (cfg.sfb && cfg.press_sf == HI_SFB_SF_ALLOC && cfg.npcpu < 1
            && (!cfg.dev_press || cfg.mix_press)) {
            fprintf(stderr, "REFUSED: --press-sf alloc needs --pressure-cpus "
                    "(the cold-read pool); --row %s has no default for "
                    "--victim-owner %s --press-site %s\n", cfg.row,
                    HI_SFB_OWN_NAMES[cfg.press_own],
                    HI_SFB_SITE_NAMES[cfg.press_site]);
            rc_exit = 1;
            goto out;
        }
        /* A `fwd` pressure needs a pair pool -- UNLESS the reader is the
         * device (ds §3.4): `fwd.dev`'s consumer is port 0 and its holder is
         * the separate pressure-holder pool, so there is no consumer/holder
         * pair to place. */
        if (cfg.sfb && cfg.press_sf == HI_SFB_SF_FWD && cfg.nccpu < 1
            && !cfg.dev_press) {
            fprintf(stderr, "REFUSED: --press-sf fwd needs --pair-cpus\n");
            rc_exit = 1;
            goto out;
        }
        if (cfg.sfb && cfg.dev_press && cfg.press_sf == HI_SFB_SF_FWD
            && cfg.nphcpu < 1) {
            fprintf(stderr, "REFUSED: fwd.dev needs a pressure holder pool "
                    "(ds §3.3)\n");
            rc_exit = 1;
            goto out;
        }
    }
    /* Every group except `none` needs the pool. */
    if ((cfg.groups_mask & ~(1u << HI_G_NONE))
        && cfg.nicpu < cfg.interf_threads) {
        fprintf(stderr, "REFUSED: --interf-cpus lists %d cpus but "
                "--interf-threads is %d\n", cfg.nicpu, cfg.interf_threads);
        rc_exit = 1;
        goto out;
    }
    {   /* victim / pressure / interferer must not share a cpu.
         * EVERY --interf-cpus entry counts, not only the first
         * --interf-threads of them: the freq pin and the 0x1a4 bracket below
         * are applied to the whole list, so a cpu that appears both there and
         * in --pressure-cpus would be disabled twice and restored wrong (see
         * hi_prefetch_disable_all). */
        int all[6 * HI_MAX_CPUS + 2], n = 0;
        all[n++] = cfg.victim_cpu;
        for (int i = 0; i < cfg.npcpu; i++) all[n++] = cfg.pcpu[i];
        for (int i = 0; i < cfg.nicpu; i++) all[n++] = cfg.icpu[i];
        for (int i = 0; i < cfg.nhcpu; i++) all[n++] = cfg.hcpu[i];
        for (int i = 0; i < cfg.nccpu; i++) all[n++] = cfg.ccpu[i];
        for (int i = 0; i < cfg.nqcpu; i++) all[n++] = cfg.qcpu[i];
        /* v2's two device-pressure roles (ds §3.7).  They belong in this loop
         * for the same reason every other role does: the freq pin and the
         * 0x1a4 bracket are applied per cpu, and a core carrying two roles
         * would be disabled twice and restored wrong. */
        for (int i = 0; i < cfg.nphcpu; i++) all[n++] = cfg.phcpu[i];
        if (cfg.dev_p0_only && cfg.p0_poll_cpu >= 0) all[n++] = cfg.p0_poll_cpu;
        if (cfg.ldir && cfg.press_shared) all[n++] = cfg.cover_cpu;
        for (int i = 0; i < n; i++)
            for (int j = i + 1; j < n; j++)
                if (all[i] == all[j]) {
                    fprintf(stderr, "REFUSED: cpu %d appears in more than one "
                            "role (victim / pressure / interferer / holder / "
                            "pair / pressure holder / port-0 poller)\n",
                            all[i]);
                    rc_exit = 1;
                    goto out;
                }
        /* NO TWO ROLES ON ONE PHYSICAL CORE (ds §2).  An SMT sibling shares
         * the L1 and the L2 with its twin, so a holder placed on the probe's
         * sibling adds no cache to forward FROM -- the probe's read becomes
         * its own L2 hit -- and a pair placed on one core forwards nothing at
         * all.  The uniqueness loop above cannot see this: 36 and 100 are
         * different cpu ids and the same core.
         *
         * A WARNING, not a refusal: plat_cpu_core_id() reads sysfs and a
         * topology it cannot read must not stop a run that a human placed
         * deliberately.  Every default layout in HI_ROWS is sibling-free. */
        for (int i = 0; i < n; i++) {
            int ci = plat_cpu_core_id(all[i]);
            if (ci < 0) continue;
            for (int j = i + 1; j < n; j++) {
                if (plat_cpu_core_id(all[j]) != ci) continue;
                if (plat_cpu_pkg(all[i]) != plat_cpu_pkg(all[j])) continue;
                fprintf(stderr, "[warn] cpu %d and cpu %d are SMT siblings of "
                        "one core; they share an L2, so whichever roles they "
                        "carry cannot forward to each other\n",
                        all[i], all[j]);
                break;
            }
        }
    }
    /* A non-zero victim rung with no pressure workers is not an error the
     * probe can prove wrong (a legitimate run may sweep only the 0 rung), but
     * it silently turns those cells into duplicates of the 0-rung ones. */
    if (cfg.npcpu == 0) {
        for (int i = 0; i < cfg.nvtgt; i++) {
            if (cfg.vtgt[i] != 0.0) {
                fprintf(stderr, "[warn] --victim-targets asks for pressure but "
                        "--pressure-cpus is empty; those cells will run with "
                        "no pressure at all\n");
                break;
            }
        }
    }
    /* Placement is a methodology requirement (ds §5: victim + pressure on the
     * victim socket, interferer on the other one), but the socket ids are a
     * property of the rig, not of the CLI -- so a mismatch is a loud warning,
     * not a refusal.  The expected packages come from --row (cfg.victim_pkg /
     * cfg.interf_pkg): h_s0dram is the mirror, so an h_hdm command line
     * copied verbatim onto that row puts every thread on the wrong socket,
     * and this is the check that says so. */
    {
        int vp = plat_cpu_pkg(cfg.victim_cpu);
        cfg.victim_pkg_actual = vp;
        cfg.interf_pkg_actual = cfg.nicpu > 0 ? plat_cpu_pkg(cfg.icpu[0]) : -1;
        if (vp != cfg.victim_pkg && !cfg.sfb_dev)
            fprintf(stderr, "[warn] --victim-cpu %d is on package %d, not the "
                    "victim socket (%d) for --row %s -- manifest.json records "
                    "victim_pkg_actual=%d, and the analysis must read THAT\n",
                    cfg.victim_cpu, vp, cfg.victim_pkg, cfg.row, vp);
        /* On a device row --victim-cpu is the BSTAT POLLER, and ds §3.7 puts
         * it on the OTHER socket from the holder pool on purpose (a poller on
         * the probe's core added 5 ns in path1 v2). */
        for (int i = 0; i < cfg.npcpu; i++) {
            int pp = plat_cpu_pkg(cfg.pcpu[i]);
            if (pp != cfg.victim_pkg) {
                fprintf(stderr, "[warn] --pressure-cpus has cpu %d on package "
                        "%d, not the victim socket (%d) for --row %s -- the "
                        "pressure must share the victim's socket\n",
                        cfg.pcpu[i], pp, cfg.victim_pkg, cfg.row);
                break;
            }
        }
        for (int i = 0; i < cfg.nicpu; i++) {
            int ip = plat_cpu_pkg(cfg.icpu[i]);
            if (ip != cfg.interf_pkg) {
                fprintf(stderr, "[warn] --interf-cpus has cpu %d on package "
                        "%d, not the interferer socket (%d) for --row %s -- "
                        "manifest.json records interf_pkg_actual=%d\n",
                        cfg.icpu[i], ip, cfg.interf_pkg, cfg.row, ip);
                break;
            }
        }
        /* ds §2: holder socket = interferer socket = pair-holder socket.  The
         * probe and the pair CONSUMERS sit on the victim socket; everything
         * that HOLDS a line sits on the holder socket.  Same reason as the
         * three loops above -- a mismatch is a loud warning, not a refusal,
         * because the socket ids are a property of the rig. */
        for (int i = 0; i < cfg.nhcpu; i++) {
            int hp = plat_cpu_pkg(cfg.hcpu[i]);
            if (hp != cfg.interf_pkg) {
                fprintf(stderr, "[warn] --holder-cpus has cpu %d on package "
                        "%d, not the holder socket (%d) for --row %s -- the "
                        "probe would not be reading that socket's L2\n",
                        cfg.hcpu[i], hp, cfg.interf_pkg, cfg.row);
                break;
            }
        }
        for (int i = 0; i < cfg.nqcpu; i++) {
            int qp = plat_cpu_pkg(cfg.qcpu[i]);
            if (qp != cfg.interf_pkg) {
                fprintf(stderr, "[warn] --pair-cpus puts pair-holder cpu %d "
                        "on package %d, not the holder socket (%d) for --row "
                        "%s -- the pressure would not be the same kind of "
                        "forward as the probe's\n",
                        cfg.qcpu[i], qp, cfg.interf_pkg, cfg.row);
                break;
            }
        }
        for (int i = 0; i < cfg.nccpu; i++) {
            int cp = plat_cpu_pkg(cfg.ccpu[i]);
            if (cp != cfg.victim_pkg) {
                fprintf(stderr, "[warn] --pair-cpus puts consumer cpu %d on "
                        "package %d, not the probe socket (%d) for --row %s\n",
                        cfg.ccpu[i], cp, cfg.victim_pkg, cfg.row);
                break;
            }
        }
        /* Overwrite the -1 placeholders written before the dry-run return.
         * plat_report_kv_int replaces an existing key (plat_report.c:kv_set),
         * so the manifest ends up with the resolved value, not two entries. */
        plat_report_kv_int(ctx->rep, "victim_pkg_actual", cfg.victim_pkg_actual);
        plat_report_kv_int(ctx->rep, "interf_pkg_actual", cfg.interf_pkg_actual);
        printf("[row] %s asks for victim s%d / interferer s%d; threads landed "
               "on victim s%d / interferer s%d\n", cfg.row, cfg.victim_pkg,
               cfg.interf_pkg, cfg.victim_pkg_actual, cfg.interf_pkg_actual);
    }

    /* ---- the memory node ------------------------------------------------ */
    if (cfg.rowd->mem_node < 0) {
        if (hdm_discover(&cfg.mem_node) != 0) {
            fprintf(stderr, "REFUSED: cannot discover the HDM node for "
                    "--row %s\n", cfg.row);
            rc_exit = 1;
            goto out;
        }
    } else {
        /* THE DRAM CONTROL for h_hdm's inversion (results README §"Results"):
         * on device HDM a cross-socket cache forward BEATS a media read, so
         * ahead_wr makes the victim faster.  That claim needs one row whose
         * home is fast -- a cold DRAM read is ~95 ns against HDM's ~360 ns,
         * so the forward (~95 + ~64 ns of UPI) should LOSE and the inversion
         * should not reproduce.  h_s0dram is the exact topological mirror of
         * h_s1dram (home local to the victim, forwarder remote), on node-0
         * DRAM, which carries none of DIMMA1's three-reset history -- that is
         * the whole reason it exists instead of h_s1dram. */
        cfg.mem_node = cfg.rowd->mem_node;
    }
    /* The DIMMA1 warning that used to sit here is GONE (2026-08-20).
     * It told every node-1 run to check `ras-mc-ctl` first, on the theory
     * that the host's unexplained resets came from a bad DIMM on that socket.
     * They did not: they are the DEVICE's Device Bias (`d2h_bypass = 1`)
     * implementation, and node-1 DRAM is ordinary memory
     * (doc/opened_issues/hdm_db_nc_host_reset.md, closed 2026-08-20).
     * The sibling refusal in device_bw_lat_probe.c that this comment used to
     * point at is gone for the same reason; the one guard that stays is
     * --row d__hdm_db, which is the actual cause. */
    printf("[row] %s -> memory node %d\n", cfg.row, cfg.mem_node);

    /* ---- core clock + the prefetch bracket ------------------------------ */
    hi_flush_init();
    /* Arm the restore path BEFORE the first system-wide side effect: both the
     * cpufreq pin and MSR 0x1a4 outlive the process, so a Ctrl-C between the
     * first pin and the handler install would leave the machine changed. */
    atexit(hi_restore);
    signal(SIGINT, hi_restore_sig);
    signal(SIGTERM, hi_restore_sig);
    /* Uncore pin. The three probes this experiment's curves are compared
     * against -- host_bw_lat, host_hdm_bw_lat, device_bw_lat -- all pin the
     * uncore ratio to 0x17 by default. This one did not until 2026-08-18, and
     * an unpinned uncore floats 0.8-2.3 GHz on this box (MSR 0x620 = 0x817,
     * measured 830 MHz at idle), which moves the victim's mesh/CHA/home
     * latency -- the bulk of y. Runs taken before that date are therefore not
     * y-comparable with the bw-lat figures. */
    if (cfg.pin_uncore) {
        int urc = plat_uncore_pin_all(0x17);
        if (urc != 0)
            fprintf(stderr, "[warn] uncore pin FAILED on at least one package "
                    "-- y is not comparable with the bw-lat curves\n");
        plat_report_kv_bool(ctx->rep, "uncore_pinned", urc == 0);
    } else {
        plat_report_kv_bool(ctx->rep, "uncore_pinned", 0);
    }
    plat_cpu_freq_pin(cfg.victim_cpu);
    for (int i = 0; i < cfg.npcpu; i++) plat_cpu_freq_pin(cfg.pcpu[i]);
    for (int i = 0; i < cfg.nicpu; i++) plat_cpu_freq_pin(cfg.icpu[i]);
    /* The holder and pair cores too.  A holder that drops to 800 MHz answers
     * the probe's snoop from a downclocked core, which moves the very latency
     * this row measures (the same trap device_bw_lat_probe's --host-hold
     * documents), and a downclocked pair consumer cannot reach its rung. */
    for (int i = 0; i < cfg.nhcpu; i++) plat_cpu_freq_pin(cfg.hcpu[i]);
    for (int i = 0; i < cfg.nccpu; i++) plat_cpu_freq_pin(cfg.ccpu[i]);
    for (int i = 0; i < cfg.nqcpu; i++) plat_cpu_freq_pin(cfg.qcpu[i]);
    if (cfg.ldir && cfg.press_shared) plat_cpu_freq_pin(cfg.cover_cpu);
    /* The hammer core too: cha_sieve_hammer() takes the ARGMAX of a counter
     * over the socket's slices, and a downclocked or prefetching core smears
     * that argmax across the neighbours of every line it touches -- which
     * would make G7 reject a list that is perfectly good. */
    if (cfg.sfb && cfg.hammer_cpu >= 0) plat_cpu_freq_pin(cfg.hammer_cpu);
    {
        int one = cfg.victim_cpu;
        hi_prefetch_disable_all(&one, 1);
        hi_prefetch_disable_all(cfg.pcpu, cfg.npcpu);
        hi_prefetch_disable_all(cfg.icpu, cfg.nicpu);
        /* CLAUDE.md's rule reaches every core that streams: a prefetch-assisted
         * pair consumer would pull lines the holder has not published yet, and
         * a prefetch-assisted holder would fetch beyond its stripe. */
        hi_prefetch_disable_all(cfg.hcpu, cfg.nhcpu);
        hi_prefetch_disable_all(cfg.ccpu, cfg.nccpu);
        hi_prefetch_disable_all(cfg.qcpu, cfg.nqcpu);
        if (cfg.ldir && cfg.press_shared)
            hi_prefetch_disable_all(&cfg.cover_cpu, 1);
        if (cfg.sfb && cfg.hammer_cpu >= 0)
            hi_prefetch_disable_all(&cfg.hammer_cpu, 1);
    }
    printf("[prefetch] MSR 0x1a4 = 0x%llx on %d cpus (restored on exit)\n",
           (unsigned long long)g_pf_disabled, g_pf_n);

    /* ---- the hugepage budget, BEFORE anything is allocated --------------- *
     * One line that would have turned the 2026-08-22 failure from "REFUSED:
     * the scan pool has too many chunks", three allocations later, into an
     * obvious shortage before the first page was touched.  It is printed for
     * the sfb rows because they are the ones that allocate in two stages and
     * whose measurement a 4 KiB fallback destroys. */
    if (cfg.sfb) {
        char hp_nr[192], hp_fr[192];
        int have = -1, freep = -1;
        snprintf(hp_nr, sizeof(hp_nr), "/sys/devices/system/node/node%d/"
                 "hugepages/hugepages-2048kB/nr_hugepages", cfg.mem_node);
        snprintf(hp_fr, sizeof(hp_fr), "/sys/devices/system/node/node%d/"
                 "hugepages/hugepages-2048kB/free_hugepages", cfg.mem_node);
        read_sysfs_first_int(hp_nr, &have);
        read_sysfs_first_int(hp_fr, &freep);
        /* The sfb rows allocate the ring, the two unused-but-shared arenas and
         * the scan pool, and nothing else: no streaming stripe (the `alloc`
         * pool walks a list) and no pair arena (the `fwd` pool does too). */
        uint64_t total = cfg.ring_b + cfg.extent_b + cfg.interf_region_b
                       + cfg.sfb_b;
        long long want = (long long)((total + HI_HP - 1) / HI_HP);
        printf("[hugepages] node %d needs %lld x 2MiB for this run (ring %llu "
               "+ scan pool %llu + the rest); node has %d, %d free\n",
               cfg.mem_node, want,
               (unsigned long long)(cfg.ring_b / HI_HP),
               (unsigned long long)(cfg.sfb_b / HI_HP), have, freep);
        if (freep >= 0 && freep < want)
            printf("[hugepages] the pool will be grown; if the kernel cannot "
                   "supply them this run REFUSES rather than falling back to "
                   "4 KiB pages\n");
    }

    /* ---- the arenas ----------------------------------------------------- */
    {
        /* AN sfb `alloc` POOL HAS NO STRIPE.  Its workers walk an aimed
         * address LIST -- lines picked by CHA slice out of the scan pool --
         * and never read `stripe`, so the default 128 MiB x 16 workers would
         * be 2 GiB of hugepages allocated and never touched, on the very node
         * whose hugepages the scan pool needs. */
        uint64_t press_total = cfg.sfb
                             ? 0
                             : cfg.pressure_ws_b * (uint64_t)cfg.npcpu;
        reserve_hugepages(cfg.mem_node, cfg.ring_b + cfg.extent_b
                          + cfg.interf_region_b + press_total);
        b_ring  = bw_alloc((size_t)cfg.ring_b,          cfg.mem_node, HI_HP);
        b_ext   = bw_alloc((size_t)cfg.extent_b,        cfg.mem_node, HI_HP);
        b_unrel = bw_alloc((size_t)cfg.interf_region_b, cfg.mem_node, HI_HP);
        if (!b_ring || !b_ext || !b_unrel) {
            fprintf(stderr, "REFUSED: arena allocation failed\n");
            rc_exit = 1;
            goto out;
        }
        bw_buf_describe(b_ring,  "solo-ring");
        bw_buf_describe(b_ext,   "co-extent");
        bw_buf_describe(b_unrel, "unrel-region");
        if (press_total) {
            b_press = bw_alloc((size_t)press_total, cfg.mem_node, HI_HP);
            if (!b_press) {
                fprintf(stderr, "REFUSED: pressure buffer allocation failed\n");
                rc_exit = 1;
                goto out;
            }
            bw_buf_describe(b_press, "pressure");
        }
        /* The pair arena is its OWN allocation (ds §3.4): 2 buffers per pair,
         * disjoint from the extent and from the unrel region.  Carving it out
         * of either would put the pressure generator's traffic on the lines
         * the probe measures, which is the one thing the x axis must not do.
         * It is small -- 8 pairs x 2 x 256 KiB = 4 MiB -- and lives on the
         * row's home node like everything else, so a pair's first pass costs
         * the same memory read the probe's would. */
        /* ldir `shared` has no pair arena at all: the consumers walk the
         * probe's extent (hi_pair.h, the shared shape). */
        /* THE SCAN POOL the address lists are cut from (ds §3.1).  It is
         * ordinary hugepages on the home node; what makes it special is that
         * the run only USES the lines of it that hash to one CHA -- about
         * 1/32 of them, halved again by the set-half split.  That is why it is
         * sized in hundreds of MiB for a ring of 512 KiB. */
        if (cfg.sfb && (cfg.sfb_dev || cfg.dev_press)) {
            /* A CELL THAT DRIVES THE DEVICE NEEDS THE WALKER WINDOW: one 1 GiB
             * page on the home node.  A walker family lies inside one 1 GiB
             * window by construction, so BOTH the probe ring (port 1, on a
             * device row) and the pressure arena (port 0) have to be solved in
             * it -- which is why a HOST probe row with device pressure takes
             * this branch too, and its ring is then enumerated from the same
             * page.  --sfb-bytes is not used.  The page is reserved by the
             * runner (hugepages-1048576kB); a fallback to 2 MiB pages cannot
             * carry a family and is refused below. */
            if (cfg.sfb_b != (1ULL << 30))
                printf("[sfb] this run drives the device: --sfb-bytes ignored, "
                       "the scan pool is the 1 GiB walker window\n");
            b_sfb = bw_alloc((size_t)1 << 30, cfg.mem_node, BW_HP_1G);
            if (!b_sfb || b_sfb->hp_bytes != BW_HP_1G || b_sfb->nchunks != 1) {
                fprintf(stderr, "REFUSED: a run that drives the device needs "
                        "ONE 1 GiB hugepage on node %d (got %s).  Reserve it:\n"
                        "  echo 1 | sudo tee /sys/devices/system/node/node%d/"
                        "hugepages/hugepages-1048576kB/nr_hugepages\n",
                        cfg.mem_node, b_sfb ? "a fallback page size" : "nothing",
                        cfg.mem_node);
                rc_exit = 1;
                goto out;
            }
            bw_buf_describe(b_sfb, "sfb-walker-window");
        } else if (cfg.sfb) {
            reserve_hugepages(cfg.mem_node, cfg.sfb_b);
            b_sfb = bw_alloc((size_t)cfg.sfb_b, cfg.mem_node, HI_HP);
            if (!b_sfb) {
                fprintf(stderr, "REFUSED: the sfb scan pool (%llu MiB) could "
                        "not be allocated\n",
                        (unsigned long long)(cfg.sfb_b >> 20));
                rc_exit = 1;
                goto out;
            }
            bw_buf_describe(b_sfb, "sfb-scan-pool");
            /* A 4 KiB SCAN POOL IS REFUSED, not accommodated.  bw_alloc falls
             * back to 4 KiB pages when the node cannot supply hugepages, and
             * for THIS experiment that silently destroys the measurement: the
             * probe's ring is 8192 lines picked by CHA slice, so they are
             * scattered one per page region -- on 2 MiB pages that is ~16 TLB
             * entries, on 4 KiB pages it is up to 8192, and every lap of the
             * ring would then pay a dTLB miss that lands inside the very
             * latency being measured.  Nothing downstream could tell that
             * apart from a busy snoop filter, which is the answer this
             * experiment is looking for. */
            if (!b_sfb->used_hugetlb || b_sfb->hp_bytes < HI_HP) {
                int want = (int)((cfg.sfb_b + HI_HP - 1) / HI_HP);
                fprintf(stderr,
                    "REFUSED: the sfb scan pool fell back to %llu KiB pages "
                    "(%d chunks).\n"
                    "  These rows need 2 MiB pages: the probe's ring is %d "
                    "lines chosen by CHA\n"
                    "  slice, so on 4 KiB pages every lap would pay a dTLB "
                    "miss INSIDE the latency\n"
                    "  being measured -- and a slower probe is exactly the "
                    "result this experiment\n"
                    "  is testing for, so it must not be produced by the "
                    "allocator.\n"
                    "  node %d needs %d free 2 MiB hugepages for this pool "
                    "ALONE, on top of the\n"
                    "  %llu MiB of chase arenas allocated before it.  Either "
                    "raise the pool:\n"
                    "    echo <n> | sudo tee /sys/devices/system/node/node%d/"
                    "hugepages/hugepages-2048kB/nr_hugepages\n"
                    "  or ask for a smaller scan pool with --sfb-bytes (it "
                    "needs ~128 pages for an\n"
                    "  `alloc` line and ~48 for a `fwd` one).\n",
                    (unsigned long long)(b_sfb->hp_bytes >> 10), b_sfb->nchunks,
                    cfg.ring_lines, cfg.mem_node, want,
                    (unsigned long long)((cfg.ring_b + cfg.extent_b
                                          + cfg.interf_region_b) >> 20),
                    cfg.mem_node);
                rc_exit = 1;
                goto out;
            }
        }
        /* NOT ON AN sfb ROW AT ALL.  Its `fwd` pressure runs the pair pool in
         * LIST mode -- the buffers are slices of an aimed address list, not
         * of a contiguous arena -- and its `alloc` pressure has no pair pool.
         * Allocating one anyway would spend hugepages, on the node whose
         * hugepages the scan pool needs, for a buffer nothing reads. */
        if (cfg.l2f && !(cfg.ldir && cfg.press_shared) && !cfg.sfb) {
            uint64_t pair_total = (uint64_t)cfg.nccpu * 2ull
                                * HI_PAIR_BUF_BYTES;
            reserve_hugepages(cfg.mem_node, pair_total);
            b_pair = bw_alloc((size_t)pair_total, cfg.mem_node, HI_HP);
            if (!b_pair) {
                fprintf(stderr, "REFUSED: pair arena allocation failed\n");
                rc_exit = 1;
                goto out;
            }
            bw_buf_describe(b_pair, "pair-arena");
        }
    }

    /* ---- the solo ring: a random full-cycle affine permutation ----------- *
     * Copied from the donor (host_bw_lat_probe.c:1483-1506): slot i holds the
     * address of slot f(i), f(i) = (a*i + b) mod n with a random odd
     * a = 1 mod 4 and odd b (Hull-Dobell: f is ONE cycle of length n).  The
     * random a is what makes the walk pseudo-random -- a fixed a collapses
     * the affine powers and the union of the samples stays LLC-resident.
     * hi_mix64() is the experiment's one PRNG (hi_chain.h). */
    {
        uint64_t n = cfg.ring_slots;
        uint64_t z = cfg.seed;
        (void)hi_mix64(&z);
        uint64_t a = 4 * (hi_mix64(&z) >> 2) + 1;
        uint64_t b = (hi_mix64(&z) | 1ULL) & (n - 1);
        uint64_t *slots = (uint64_t *)b_ring->base;
        for (uint64_t i = 0; i < n; i++)
            slots[i] = (uint64_t)(uintptr_t)b_ring->base
                     + (((a * i + b) & (n - 1)) * 8);
        printf("[ring] %llu slots, affine a=%#llx b=%#llx\n",
               (unsigned long long)n, (unsigned long long)a,
               (unsigned long long)b);
    }

    /* ---- sfb: the map, the per-CHA counters and the address lists -------- *
     * ds §4.3 steps 0.5 and 2, in that order and BEFORE any pool is spawned:
     * a stale map or a slice the pool cannot fill must stop the run while it
     * still costs nothing. */
    if (cfg.sfb) {
        env.ctx = ctx;
        env.cfg = &cfg;
        env.sfb_pool = b_sfb;
        env.cha_prog    = -1;
        env.cha_tid     = PLAT_CHA_TID_OFF;
        env.cha_tid_cpu = -1;
        for (int i = 0; i < HI_SFB_NREL; i++) {
            env.pass1_ins[i] = env.pass5_ins[i] = -1.0;
            env.dev_ins_per_op[i] = -1.0;
        }
        env.arena_hist_min = -1;
        env.arena_hist_max = 0;
        env.arena_bucket_n   = -1;
        env.arena_bucket_max = 0;
        env.arena_bucket_ok  = -1;
        env.pin_hist_min   = -1;
        env.pin_hist_max   = -1;
        env.pin_sets       = -1;
        env.pin_overlap    = 0;
        env.pin_skipped_family = -1;
        env.pin_purity     = -1.0;
        /* -1 = G18 HAS NOT RUN YET, which is not the same as "it ran and
         * failed" -- the CSV writes empty for the first and 0 for the second,
         * and only the second voids the column. */
        env.clst_selftest  = -1;
        env.last_rep  = -1;              /* no (rep, rung) seen yet */
        env.last_rung = -1e300;
        /* -1 = "not measured", so a manifest never reports a density of 0 for
         * a histogram that was simply never computed. */
        env.mix_host_hist_min = env.mix_host_hist_max = -1;
        env.nr_bucket_n = -1;
        env.nr_bucket_max = env.nr_set_max = -1;

        /* G11 (ds §4.3 step 0.5).  Not "cut the matrix down" -- a REFUSAL,
         * because every failure here means the file is not this machine's
         * map, and enumerating from someone else's table produces lines that
         * look right and land in the wrong slice. */
        plat_addr_map_init(&cfg.amap);
        if (plat_addr_map_load(&cfg.amap, cfg.walk_map) != 0) {
            fprintf(stderr, "REFUSED: cannot read --walk-map %s\n",
                    cfg.walk_map);
            rc_exit = 1;
            goto out;
        }
        if (!cfg.amap.linear || cfg.amap.base_cha < 0
            || plat_addr_nsets(&cfg.amap) == 0 || cfg.amap.c0 < 0) {
            fprintf(stderr,
                "REFUSED: --walk-map %s is not usable for this experiment "
                "(G11):\n"
                "  linear=%d (needs 1: the XOR model was rejected otherwise)\n"
                "  base_cha=%d (needs >= 0)\n"
                "  set range=[%d,%d] -> %u sets (needs a VERIFIED range; a\n"
                "    guessed set index makes set_half separate nothing)\n"
                "  high table c0=%d (needs >= 0: the lists span many 1 GiB\n"
                "    windows and a window-limited map refuses most of them)\n",
                cfg.walk_map, cfg.amap.linear, cfg.amap.base_cha,
                cfg.amap.set_lo, cfg.amap.set_hi, plat_addr_nsets(&cfg.amap),
                cfg.amap.c0);
            rc_exit = 1;
            goto out;
        }
        plat_report_kv(ctx->rep, "walk_map", "%s", cfg.walk_map);
        plat_report_kv_int(ctx->rep, "map_set_lo", cfg.amap.set_lo);
        plat_report_kv_int(ctx->rep, "map_set_hi", cfg.amap.set_hi);
        plat_report_kv_int(ctx->rep, "map_nslice", cfg.amap.nslice);
        plat_report_kv_int(ctx->rep, "map_hi_windows", cfg.amap.hi_windows);
        plat_report_kv_int(ctx->rep, "map_hi_residual", cfg.amap.hi_residual);

        chah = plat_cha_open(2);
        if (!chah) {
            fprintf(stderr, "REFUSED: plat_cha_open failed -- these rows read "
                    "ONE CHA's counters and cannot fall back to a socket sum "
                    "(the pressure is aimed at one slice, so a 34-slice sum "
                    "moves by a few percent while the slice moves by orders "
                    "of magnitude)\n");
            rc_exit = 1;
            goto out;
        }
        env.chah = chah;

        if (cfg.sfb_dev || cfg.dev_press) {
            int hdm_node = -1;
            if (hdm_discover(&hdm_node) != 0) {
                fprintf(stderr, "REFUSED: hdm_discover failed; the walker window "
                        "cannot be proven outside the HDM range\n");
                rc_exit = 1; goto out;
            }
            uint64_t nmax_dev = (uint64_t)((cfg.warmup_s + cfg.window_s) / 20e-6) + 64;
            /* THE POLLER'S CORE IS NOT THE SAME ON THE TWO SHAPES.  On a device
             * PROBE row the poller is the probe's own thread (--victim-cpu) and
             * it reads both ports; on a HOST probe row --victim-cpu is the
             * measured chase and port 0 needs a core of its own (ds §3.7). */
            int poll_cpu = cfg.dev_p0_only ? cfg.p0_poll_cpu : cfg.victim_cpu;
            if (hi_dev_open(&g_dev, cfg.bdf_s, poll_cpu, nmax_dev) != 0) {
                rc_exit = 1; goto out;
            }
            env.dev = &g_dev;
            if (hi_dev_window(&g_dev, b_sfb, &cfg.amap, hdm_node) != 0) {
                rc_exit = 1; goto out;
            }
            g_dev.hint1      = cfg.dev_hint;
            g_dev.hint0      = cfg.dev_hint_tgen;
            g_dev.p1_on      = cfg.sfb_dev;
            g_dev.arena_port      = cfg.arena_port;
            g_dev.arena_serialize = cfg.arena_serialize;
            g_dev.ring_block = (uint64_t)cfg.ring_block;
            g_dev.cur_block  = cfg.sfb_dev ? &g_cur_block : NULL;
            plat_report_kv(ctx->rep, "bdf", "%s", cfg.bdf_s);
            plat_report_kv(ctx->rep, "walk_id", "0x%016llx", (unsigned long long)g_dev.walk_id);
            plat_report_kv(ctx->rep, "bitstream_timestamp", "0x%016llx", (unsigned long long)g_dev.bitstream_ts);
            plat_report_kv(ctx->rep, "window_pa", "0x%016llx", (unsigned long long)g_dev.win_pa);
            plat_report_kv_int(ctx->rep, "hdm_node", hdm_node);
            plat_report_kv(ctx->rep, "m2_log", "%s", cfg.m2_log);
            plat_report_kv(ctx->rep, "m3_dir", "%s", cfg.m3_dir);
            plat_report_kv_int(ctx->rep, "pci_command", plat_pcie_command(cfg.bdf_s));
            plat_report_kv(ctx->rep, "dev_hint", "%s",
                           cfg.dev_hint == TGEN_HINT_RD_NC    ? "rd_nc"
                           : cfg.dev_hint == TGEN_HINT_RD_OWNED ? "rd_owned"
                                                                : "rd_shared");
            plat_report_kv_int(ctx->rep, "poll_cpu", poll_cpu);
            printf("[sfb] device probe: %s TIMESTAMP 0x%016llx WALK_ID 0x%016llx, window PA "
                   "0x%016llx on node %d, poller cpu %d\n", cfg.bdf_s,
                   (unsigned long long)g_dev.bitstream_ts, (unsigned long long)g_dev.walk_id,
                   /* poll_cpu, NOT victim_cpu.  On a HOST probe row driving
                    * port 0 they are DIFFERENT cores (36 and 61 on sfb_intraC)
                    * and it is the poller that hi_dev_open() pins; printing the
                    * probe's core here said the BSTAT poller sat on top of the
                    * measured thread, which is the one thing this row is built
                    * to avoid. */
                   (unsigned long long)g_dev.win_pa, cfg.mem_node, poll_cpu);
        }

        hi_list_chunk_t chunks[4096];
        int nch = sfb_chunks_of(b_sfb, chunks,
                                (int)(sizeof chunks / sizeof chunks[0]));
        if (nch < 0) {
            /* Unreachable through the 4 KiB refusal above: 4096 chunks is
             * 8 GiB of 2 MiB pages even if none of them merge.  Kept as a
             * bound rather than an assert, and it names what to change. */
            fprintf(stderr, "REFUSED: the scan pool is %d physically separate "
                    "chunks, over the %d this build enumerates.  With 2 MiB "
                    "pages that needs a --sfb-bytes above 8 GiB; lower it.\n",
                    b_sfb->nchunks, (int)(sizeof chunks / sizeof chunks[0]));
            rc_exit = 1;
            goto out;
        }
        long yx = 0, yy = 0;
        if (strcmp(cfg.cha_x_s, "auto") == 0 && cfg.sfb_dev) {
            /* A device row has no probe core to hammer from and its pool is
             * ONE window where every slice yields the same -- so `auto` is
             * "the CHA of one line of the window, as the hammer core sees it"
             * (the same line walker_probe's G0 calibrates on, page 1). */
            static const plat_cha_evt_t HAM1[1] = {
                { "TOR_INSERTS.IA", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
                  (uint64_t)TOR_XTRA_IA << TOR_XTRA_SHIFT },
            };
            uint64_t best = 0, second = 0;
            volatile uint64_t *va = (volatile uint64_t *)
                ((char *)b_sfb->chunks[0].virt + (64u << 12));
            if (plat_cha_program(chah, HAM1, 1) < 0) { rc_exit = 1; goto out; }
            cfg.cha_x = cha_sieve_hammer(chah, cfg.home_sock, 0, cfg.hammer_cpu,
                                         va, HI_SFB_HAMMER_K, &best, &second);
            int mapped = plat_addr_cha_of(&cfg.amap, b_sfb->chunks[0].phys + (64u << 12));
            printf("[sfb] device row cha-x auto: hammer -> %d (best %llu second %llu), "
                   "map -> %d\n", cfg.cha_x, (unsigned long long)best,
                   (unsigned long long)second, mapped);
            if (cfg.cha_x >= 0 && cfg.cha_x != mapped)
                fprintf(stderr, "[warn] hammer (%d) and map (%d) disagree on the "
                        "cha-x line -- the map is the one the family is solved "
                        "from\n", cfg.cha_x, mapped);
            if (cfg.cha_x < 0) cfg.cha_x = mapped;
            yx = (long)(b_sfb->bytes / HI_LINE / (unsigned)cfg.amap.nslice / 2);
        } else if (strcmp(cfg.cha_x_s, "auto") == 0)
            cfg.cha_x = sfb_pick_cha(&cfg.amap, chunks, nch,
                                     HI_LISTS_SET_HALF_PROBE, -1, &yx);
        else
            cfg.cha_x = atoi(cfg.cha_x_s);
        if (strcmp(cfg.cha_y_s, "auto") == 0)
            cfg.cha_y = sfb_pick_cha(&cfg.amap, chunks, nch,
                                     HI_LISTS_SET_HALF_PRESS, cfg.cha_x, &yy);
        else
            cfg.cha_y = atoi(cfg.cha_y_s);
        if (cfg.cha_x < 0 || cfg.cha_y < 0 || cfg.cha_x == cfg.cha_y) {
            fprintf(stderr, "REFUSED: could not resolve CHA X / Y (got %d / "
                    "%d).  They must differ: Y is the CONTROL, and a control "
                    "on the slice under test measures nothing\n",
                    cfg.cha_x, cfg.cha_y);
            rc_exit = 1;
            goto out;
        }
        printf("[sfb] CHA X = %d (socket %d, the snoop filter under test), "
               "CHA Y = %d (the control); scan pool %llu MiB, yields %ld / "
               "%ld lines\n", cfg.cha_x, cfg.home_sock, cfg.cha_y,
               (unsigned long long)(cfg.sfb_b >> 20), yx, yy);

        /* THE CALIBRATION LEAVES THIS THREAD PINNED TO THE HAMMER CORE, and
         * that is the placement we want.  cha_sieve_hammer() pins its caller
         * (it must: the argmax is over the socket's slices as seen by THIS
         * core), and the hammer core is the one cpu the row assigns to no
         * other role.  So main -- which from here on only sleeps, polls and
         * writes the report -- ends up on a core that is not the probe's, not
         * a holder's and not the pressure's. */
        /* THE REPORT OWNS THIS STREAM (plat_report.h: "do not fclose() it
         * yourself") -- it closes every raw/ stream in plat_report_close().
         * Closing it here as well was a double close, and it took the process
         * down with SIGSEGV at exp_finish AFTER the calibration had succeeded:
         * the run directory kept an empty result.csv, no manifest, and the
         * whole of stdout was lost with the unflushed buffer.  Measured
         * 2026-08-22, log/ldir_sf_busy/calib_20260822_2250/. */
        FILE *clf = plat_report_raw(ctx->rep, "sfb_calib.log");
        if (sfb_build_lists(&env, &cfg, clf) != 0) {
            if (clf) fflush(clf);
            rc_exit = 1;
            goto out;
        }
        plat_report_say(ctx->rep,
            "[sfb] lists built in %.2f s: ring %ld lines on CHA %d, arena "
            "%ld lines; sampled purity %.4f (G7 wants >= %.2f)\n",
            cfg.list_calib_s, env.ring_n, cfg.cha_x,
            env.arena_n[cfg.rels[0]], env.purity_min, HI_SFB_PURITY_MIN);
        if (env.purity_min >= 0.0 && env.purity_min < HI_SFB_PURITY_MIN)
            fprintf(stderr, "[warn] G7: the worst list's purity is %.4f, below "
                    "%.2f -- the enumeration and the machine disagree, and "
                    "every cell of this run will carry the purity gate bit\n",
                    env.purity_min, HI_SFB_PURITY_MIN);
        if (clf) fflush(clf);

        plat_report_kv_int(ctx->rep, "cha_x", cfg.cha_x);
        plat_report_kv_int(ctx->rep, "cha_y", cfg.cha_y);
        plat_report_kv_int(ctx->rep, "cha_home_sock", cfg.home_sock);
        plat_report_kv_int(ctx->rep, "cha_req_sock", cfg.req_sock);
        plat_report_kv(ctx->rep, "ingress_side", "%s", cfg.ingress_side_s);
        plat_report_kv(ctx->rep, "press_sf", "%s", HI_SFB_SF_NAMES[cfg.press_sf]);
        plat_report_kv(ctx->rep, "victim_owner", "%s",
                       HI_SFB_OWN_NAMES[cfg.press_own]);
        plat_report_kv(ctx->rep, "press_site", "%s",
                       HI_SFB_SITE_NAMES[cfg.press_site]);
        plat_report_kv(ctx->rep, "press_hint", "%s",
                       cfg.press_hint != HI_SFB_HINT_NONE
                           ? HI_SFB_HINT_NAMES[cfg.press_hint] : "");
        plat_report_kv(ctx->rep, "campaign_kind", "%s",
                       cfg.campaign_quick ? "quick" : "normal");
        plat_report_kv(ctx->rep, "cha_rel", "%s", cfg.cha_rel_s);
        plat_report_kv(ctx->rep, "press_release", "%s",
                       cfg.release >= 0 ? HI_SFB_RELEASE_NAMES[cfg.release]
                                        : "none");
        plat_report_kv_int(ctx->rep, "ring_lines", (long long)env.ring_n);
        plat_report_kv_int(ctx->rep, "ring_block", cfg.ring_block);
        plat_report_kv_int(ctx->rep, "arena_lines",
                           (long long)env.arena_n[cfg.rels[0]]);
        plat_report_kv_int(ctx->rep, "arena_band_k", cfg.arena_band_k);
        /* G14's first half, recorded whether or not it was JUDGED: on a
         * `cleanevict` control the histogram is not a gate, but it is still
         * the fact that says the arena spread the way the cell claims. */
        plat_report_kv_int(ctx->rep, "arena_set_hist_min", env.arena_hist_min);
        plat_report_kv_int(ctx->rep, "arena_set_hist_max", env.arena_hist_max);
        /* G23 (mixture_pressure ds §5.3), recorded whether or not it REFUSED:
         * the `nonres` control passes --arena-band-bits 0 on purpose and its
         * collapse is the measurement, so the bucket count must be a manifest
         * fact and not only a message on stderr. */
        plat_report_kv_int(ctx->rep, "arena_bucket_n", env.arena_bucket_n);
        plat_report_kv_int(ctx->rep, "arena_bucket_max", env.arena_bucket_max);
        plat_report_kv_int(ctx->rep, "arena_bucket_ok", env.arena_bucket_ok);
        /* ---- v2.1's PIN POOL (ds §14.8) ---------------------------------
         * All of it, whether or not it was judged: the construction IS these
         * numbers, and a reader who cannot see P, the histogram and the
         * overlap cannot check the P + N_dev arithmetic the whole line rests
         * on.  pin_overlap_dev_family MUST be 0 -- a pin line that is also a
         * family line would be a host/device ping-pong counted as a pin. */
        /* ---- device_tracked_driver (ds 2026-08-25 §5.2) ------------------ */
        plat_report_kv_int(ctx->rep, "arena_port", cfg.arena_port);
        plat_report_kv(ctx->rep, "arena_mode", "%s", cfg.arena_serialize ? "serialize" : "pressure");
        plat_report_kv_int(ctx->rep, "poke_us", cfg.poke_us);
        plat_report_kv_int(ctx->rep, "poke_cpu", cfg.poke_cpu);
        plat_report_kv_int(ctx->rep, "arena_band_bits", cfg.arena_band_bits);
        plat_report_kv_int(ctx->rep, "pin_ways", cfg.pin_ways);
        if (cfg.pin_ways > 0) {
            plat_report_kv_int(ctx->rep, "pin_lines",
                               (long long)env.pin_n[cfg.rels[0]]);
            plat_report_kv_dbl(ctx->rep, "pin_gib_s", cfg.pin_gib_s);
            plat_report_kv(ctx->rep, "pin_cpus", "%s",
                           cfg.pair_cpus ? cfg.pair_cpus : "");
            plat_report_kv_int(ctx->rep, "pin_hist_min", env.pin_hist_min);
            plat_report_kv_int(ctx->rep, "pin_hist_max", env.pin_hist_max);
            plat_report_kv_int(ctx->rep, "pin_sets", env.pin_sets);
            plat_report_kv_int(ctx->rep, "pin_overlap_dev_family",
                               env.pin_overlap);
            /* NOT the same number, see sfb_build_pin(): this one SHOULD equal
             * the whole family, because both lists come out of one window
             * through one band filter. */
            plat_report_kv_int(ctx->rep, "pin_family_lines_skipped",
                               env.pin_skipped_family);
            plat_report_kv_dbl(ctx->rep, "pin_purity", env.pin_purity);
            plat_report_kv_int(ctx->rep, "n_dev_per_set",
                               cfg.arena_band_k
                                 ? cfg.arena_lines_want / cfg.arena_band_k : -1);
        }
        /* THE FAMILY'S FULL DIMENSION, and it is a result and not a setting
         * (dcoh_set_assoc ds §3.2, §7).  m_full is how many free bits the
         * set constraint left inside the window, so 2^m_full is the largest
         * arena that constraint can ever yield: the k ladder simply STOPS
         * there, and a rung above it is `absent`, not a failure.  Recorded on
         * every device pressure, because the same number bounds every device
         * arena this probe can build. */
        if (cfg.dev_press) {
            plat_report_kv_int(ctx->rep, "m_full", g_dev.m0_full);
            plat_report_kv_int(ctx->rep, "arena_k", g_dev.k0);
        }
        if (cfg.sfb_dev)
            plat_report_kv_int(ctx->rep, "ring_m_full", g_dev.m1_full);
        /* ---- THE MIXTURE LINE (mixture-line ds §7) -----------------------
         * The two COMMANDED ladders are per-cell and live in the CSV; what
         * belongs here is the line-level construction -- r, the two arenas,
         * G-M3's verdict, and the two same-day pure-line runs the additive
         * prediction is anchored on (ds §4.3, gate G-M5).  The anchors are
         * RECORDED, NOT VERIFIED: this process cannot know whether the run at
         * that path is the line it claims to be, and a check that only looks
         * at a path would be theatre. */
        if (cfg.mix_press) {
            plat_report_kv_dbl(ctx->rep, "mix_ratio", cfg.mix_ratio);
            plat_report_kv_int(ctx->rep, "mix_host_lines",
                               (long long)env.harena_n[cfg.rels[0]]);
            plat_report_kv_int(ctx->rep, "mix_dev_lines",
                               (long long)env.arena_n[cfg.rels[0]]);
            plat_report_kv(ctx->rep, "mix_host_cpus", "%s",
                           cfg.pressure_cpus ? cfg.pressure_cpus : "");
            plat_report_kv_int(ctx->rep, "mix_dev_sets", env.mix_dev_sets);
            plat_report_kv_int(ctx->rep, "mix_host_sets", env.mix_host_sets);
            plat_report_kv_int(ctx->rep, "mix_sets_uncovered",
                               env.mix_uncovered);
            plat_report_kv_int(ctx->rep, "mix_family_lines_skipped",
                               (long long)env.mix_overlap_skipped);
            plat_report_kv_int(ctx->rep, "gate_m3_ok",
                               env.mix_uncovered == 0 ? 1 : 0);
            plat_report_kv(ctx->rep, "mix_anchor_host_run", "%s",
                           cfg.mix_anchor_host ? cfg.mix_anchor_host : "");
            plat_report_kv(ctx->rep, "mix_anchor_dev_run", "%s",
                           cfg.mix_anchor_dev ? cfg.mix_anchor_dev : "");
            plat_report_kv(ctx->rep, "mix_dev_release", "%s",
                           HI_SFB_RELEASE_NAMES[cfg.dev_release]);
        }
        /* ---- THE MIXTURE-RESIDENT LINE (ds §7).  Everything a reader needs
         * to say WHICH construction produced the CSV, including the two
         * numbers dev_miss_frac was interpolated between and where they were
         * measured -- a miss fraction quoted without them is a ratio of
         * unknown references. */
        if (cfg.mixres) {
            char arms[96]; arms[0] = '\0';
            for (int i = 0; i < cfg.narms; i++) {
                if (i) strncat(arms, ",", sizeof arms - strlen(arms) - 1);
                strncat(arms, HI_SFB_MIX_ARM_NAMES[cfg.mix_arms[i]],
                        sizeof arms - strlen(arms) - 1);
            }
            plat_report_kv(ctx->rep, "mix_arms", "%s", arms);
            plat_report_kv_int(ctx->rep, "mix_host_lines_per_set",
                               HI_SFB_ALLOC_LINES_PER_SET);
            plat_report_kv_int(ctx->rep, "mix_host_hist_min",
                               env.mix_host_hist_min);
            plat_report_kv_int(ctx->rep, "mix_host_hist_max",
                               env.mix_host_hist_max);
            plat_report_kv_int(ctx->rep, "mix_nonres_mult", cfg.mix_nonres_mult);
            plat_report_kv_int(ctx->rep, "mix_nonres_lines",
                               (long long)cfg.arena_lines_nr);
            plat_report_kv_int(ctx->rep, "mix_nonres_bucket_n",
                               env.nr_bucket_n);
            plat_report_kv_int(ctx->rep, "mix_nonres_bucket_max",
                               env.nr_bucket_max);
            plat_report_kv_int(ctx->rep, "mix_nonres_set_max", env.nr_set_max);
            plat_report_kv_int(ctx->rep, "n_dev_per_set",
                               cfg.arena_band_k
                                 ? cfg.arena_lines_want / cfg.arena_band_k : -1);
            plat_report_kv_dbl(ctx->rep, "t_hit_ns", cfg.t_hit_ns);
            plat_report_kv_dbl(ctx->rep, "t_cold_ns", cfg.t_cold_ns);
            plat_report_kv(ctx->rep, "dcoh_geom_src", "%s",
                           cfg.dcoh_geom_src ? cfg.dcoh_geom_src : "");
        }
        if (cfg.num_of_slices > 0)
            plat_report_kv_int(ctx->rep, "num_of_slices", cfg.num_of_slices);
        plat_report_kv_int(ctx->rep, "same_set_band", cfg.same_set_band);
        if (cfg.dev_press && cfg.press_sf == HI_SFB_SF_FWD)
            plat_report_kv(ctx->rep, "press_holder_cpus", "%s",
                           cfg.press_holder_cpus_s ? cfg.press_holder_cpus_s : "");
        if (cfg.dev_p0_only)
            plat_report_kv_int(ctx->rep, "p0_poll_cpu", cfg.p0_poll_cpu);
        plat_report_kv_dbl(ctx->rep, "phase_solo_s", cfg.solo_s);
        plat_report_kv_dbl(ctx->rep, "phase_warmup_s", cfg.warmup_s);
        plat_report_kv_dbl(ctx->rep, "phase_window_s", cfg.window_s);
        plat_report_kv_dbl(ctx->rep, "phase_recovery_s", cfg.recovery_s);
        plat_report_kv_dbl(ctx->rep, "list_purity_min", env.purity_min);
        plat_report_kv_dbl(ctx->rep, "list_calib_s", cfg.list_calib_s);
        plat_report_kv_int(ctx->rep, "same_set_k",
                           cfg.rels[0] == HI_SFB_REL_SAME_SET ? cfg.same_set_k
                                                              : -1);
        plat_report_kv(ctx->rep, "pmon_passes", "%s", cfg.pmon_passes_s);
        /* ---- the v2.3 census's manifest keys (ds 2026-08-25 update §7) ----
         * A reader of raw/pmon_passes.csv has to be able to tell a class
         * average from a one-core column, and a validated umask from a guess,
         * WITHOUT knowing which pass numbers meant what on the day. These four
         * keys carry that. */
        {
            /* Which of the requested passes filter FILTER0, and onto which
             * cpu. Written as the RESOLVED cpu, not the role, because that is
             * the thing gate U10 checks against. Passes 6/7 take the probe
             * core and pass 8 the first pressure core (ds §5). */
            int tid_probe = -1, tid_press = -1, filter0 = 0;
            for (int i = 0; i < cfg.npasses; i++) {
                const int g = sfb_pass_group(&cfg, cfg.passes[i]);
                if (g < 0) continue;
                int cpu = -1;
                const int t = sfb_pass_tid(&cfg, g, &cpu);
                if (t == PLAT_CHA_TID_OFF) continue;
                filter0 = 1;
                if (bw_pmon_sfb_tid_role((bw_pmon_group_t)g) == BW_PMON_TID_PROBE)
                    tid_probe = t;
                else
                    tid_press = t;
                plat_report_kv(ctx->rep,
                               bw_pmon_sfb_tid_role((bw_pmon_group_t)g)
                                   == BW_PMON_TID_PROBE ? "tid_probe_cpu"
                                                        : "tid_press_cpu",
                               "%d (core_id %d)", cpu, plat_cpu_core_id(cpu));
            }
            plat_report_kv_int(ctx->rep, "filter0_written", filter0);
            plat_report_kv_int(ctx->rep, "tid_probe", tid_probe);
            plat_report_kv_int(ctx->rep, "tid_press", tid_press);
            /* The three encodings the guide does not carry (ds §4.7). The
             * VERDICT is not decided here -- it is read off the run -- so the
             * key records which of them this invocation actually programmed,
             * and `pass` / `dead` is written into the results index by hand
             * once the readings are in. `not_run` is the honest default. */
            int undoc = 0;
            for (int i = 0; i < cfg.npasses; i++) {
                const int g = sfb_pass_group(&cfg, cfg.passes[i]);
                if (g >= 0 && bw_pmon_sfb_is_undoc((bw_pmon_group_t)g)) undoc = 1;
            }
            plat_report_kv(ctx->rep, "undoc_umask_ab", "%s",
                           undoc ? "programmed (pass 11; verdict from the "
                                   "readings, see raw/pmon_passes.csv)"
                                 : "not_run");
            /* How many CHA boxes actually answered, per socket. A census pass
             * writes one row per box, so this is the row count a reader should
             * expect -- and the difference from PLAT_CHA_MAX is the source of
             * the ~48 MSR EIO lines per cell that are known noise. */
            plat_report_kv(ctx->rep, "census_chas", "s0=%d s1=%d",
                           plat_cha_nactive(chah, 0), plat_cha_nactive(chah, 1));
        }
        plat_report_kv_int(ctx->rep, "hammer_cpu", cfg.hammer_cpu);
        /* OVERWRITE the `cha_group` key.  --cha-group selects the SAMPLER's
         * event table, and these rows do not start the sampler -- each cell
         * programs one of the four sfb pass groups instead, and the CSV's
         * cha_group column carries the one that cell used.  Leaving
         * "tor_drd" in the manifest would name a group this run never
         * programmed. */
        plat_report_kv(ctx->rep, "cha_group", "sfb passes %s (per cell; the "
                       "row's CSV column names the group each cell used)",
                       cfg.pmon_passes_s);

        /* ---- the CLST witness (--clst, ds §14.11 item 19) -----------------
         * Armed on the DEVICE FAMILY's PA SPAN, with the hardware noise filter
         * ON.  Two choices worth stating:
         *
         *   THE SPAN, not the 1 GiB window.  The pin pool lives in the same
         *   window and drives 168 M RFO/s; a window-wide filter would offer
         *   every one of those beats to the ring.  The span still contains pin
         *   lines -- a walker family is an affine subspace, not a run -- but it
         *   is orders of magnitude smaller.
         *
         *   THE NOISE FILTER STAYS ON, and it is what makes the span good
         *   enough: it drops `ip = I -> I` beats, i.e. every transition in
         *   which the DEVICE's copy did not change.  The pin pool's lines are
         *   never in the device's cache, so its traffic is exactly that.  What
         *   survives is what this run is asking about -- beats where the
         *   device's own state moved. */
        if (cfg.clst && cfg.dev_press) {
            uint64_t lo = UINT64_MAX, hi = 0;
            for (int r = 0; r < cfg.nrels; r++) {
                hi_sfb_rel_t rel = cfg.rels[r];
                if (!env.dev_arena_ok[rel]) continue;
                for (long i = 0; i < env.arena_n[rel]; i++) {
                    uint64_t pa = plat_walk_addr(&env.dev_arena[rel],
                                                 (uint32_t)i, 0);
                    if (pa < lo) lo = pa;
                    if (pa > hi) hi = pa;
                }
            }
            if (lo > hi) {
                fprintf(stderr, "REFUSED: --clst but the device family has no "
                        "addresses to filter on\n");
                rc_exit = 1; goto out;
            }
            env.clst_lo = lo;
            env.clst_hi = hi + HI_LINE;
            int ccpu = cfg.clst_cpu >= 0 ? cfg.clst_cpu : cfg.hammer_cpu;
            /* clst_mon_start()'s poll thread inherits THIS thread's affinity,
             * so the pin has to happen around the call (sf_evict_ack's shape).
             * A poller sharing the probe's core would be measured by it. */
            plat_cpu_pin(ccpu);
            clst_mon_cfg_t mc;
            memset(&mc, 0, sizeof mc);
            mc.bdf          = cfg.bdf_s;
            mc.filter_addr  = cfg.clst_nofilter ? 0 : env.clst_lo;
            mc.filter_size  = cfg.clst_nofilter ? 0 : env.clst_hi - env.clst_lo;
            /* --clst-nofilter turns off BOTH hardware filters.  The noise
             * filter drops `ip = I -> I` beats -- transitions in which the
             * DEVICE's copy did not change -- and that is exactly what a host
             * access to a line the device does NOT hold looks like.  So with
             * it on, "the device was never holding these lines" and "nothing
             * happened" are the same reading, and only one of them is a
             * result. */
            mc.filter_noise = cfg.clst_nofilter ? 0 : 1;
            env.clst = clst_mon_start(&mc);
            /* LET THE MONITOR GO LIVE.  device_arm.c's clst_phase() -- the one
             * CLST consumer in this repo with a working positive control --
             * sleeps 300 ms here, and it is not decoration: the channels and
             * the poll thread need to be up before anything is expected of
             * them, and a run that skips it reads its own start-up as
             * "no traffic". */
            usleep(300000);
            plat_cpu_pin(cfg.victim_cpu);
            if (!env.clst) {
                fprintf(stderr, "REFUSED: clst_mon_start failed (BAR armed?)\n");
                rc_exit = 1; goto out;
            }
            /* ---- G18a: IS THE MONITOR BLOCK EVEN RUNNING? ------------------
             * The shared 48-bit timer free-runs while the monitor is STARTed
             * and is FROZEN when it is stopped, so two reads a millisecond
             * apart answer "is this thing on" WITHOUT needing any traffic to
             * have happened.  It is worth its own check because a stopped
             * monitor and a monitor that saw nothing report identically in
             * every count -- all zeros -- and only one of them is a result. */
            {
                struct avmm_mem am;
                uint64_t t0 = 0, t1 = 0;
                if (avmm_mem_open(&am, cfg.bdf_s, 2, 0) == 0) {
                    clst_global_read_timer(&am, &t0);
                    usleep(1000);
                    clst_global_read_timer(&am, &t1);
                    avmm_mem_close(&am);
                }
                int alive = (t1 != t0);
                plat_report_kv_bool(ctx->rep, "clst_timer_running", alive);
                printf("[clst] G18a aliveness: shared timer %llu -> %llu over "
                       "1 ms -> %s\n", (unsigned long long)t0,
                       (unsigned long long)t1,
                       alive ? "RUNNING" : "FROZEN (the monitor is not started "
                       "-- every CLST number this run reports is void)");
                if (!alive)
                    fprintf(stderr, "[warn] the CLST monitor's shared timer is "
                            "not advancing.  Its counters cannot be read as "
                            "\"no snoops\"; they are \"no capture\".\n");
            }
            /* A BAR2 view of our own, kept for the per-cell RE-ARM below.
             * clst_mon_t's handle is private and this needs no coordination
             * with it: clst_monitor_enable() is one MMIO write. */
            /* WRITABLE -- the whole point of this handle is the per-cell
             * RESET+START.  It was opened read-only until 2026-08-26, so
             * every re-arm returned -EPERM, the rings were never cleared and
             * the run reported a complete set of CLST zeros that read exactly
             * like "the host never snooped the device" (12 of 12 cells,
             * device_cached_not_tracked section 13). */
            env.clst_mem_ok = (avmm_mem_open(&env.clst_mem, cfg.bdf_s, 2, 1) == 0);
            if (!env.clst_mem_ok) {
                fprintf(stderr, "REFUSED: --clst needs a WRITABLE BAR2 view "
                        "for the per-cell re-arm and could not open one.  "
                        "Without it the monitor's rings are never cleared and "
                        "its counters read as zeros that cannot be told from "
                        "\"no snoops\".\n");
                return 2;
            }
            plat_report_kv_int(ctx->rep, "clst_poll_cpu", ccpu);
            plat_report_kv(ctx->rep, "clst_filter_pa", "0x%llx..0x%llx",
                           (unsigned long long)env.clst_lo,
                           (unsigned long long)env.clst_hi);
            plat_report_kv_int(ctx->rep, "clst_filter_bytes",
                               (long long)(env.clst_hi - env.clst_lo));
            if (cfg.clst_nofilter)
                printf("[clst] armed with NO address filter AND NO noise "
                       "filter (diagnostic), poll cpu %d\n", ccpu);
            else
            printf("[clst] armed on PA 0x%llx..0x%llx (%llu KiB, the device "
                   "family's span), noise filter ON, poll cpu %d\n",
                   (unsigned long long)env.clst_lo,
                   (unsigned long long)env.clst_hi,
                   (unsigned long long)((env.clst_hi - env.clst_lo) >> 10), ccpu);
        }

        /* ds §4.3 step 2: the calibration IS a deliverable.  A run that only
         * wants to know whether the map still describes this machine stops
         * here, having spawned no pool and driven no traffic. */
        if (cfg.calib_only) {
            if (cfg.sfb_dev) {
                FILE *slf = plat_report_raw(ctx->rep, "sfb_calib_walk.log");
                int sh = hi_dev_shadow(&g_dev, 1, slf);
                if (slf) fflush(slf);
                plat_report_say(ctx->rep, "[sfb] G12 shadow compare of the ring "
                                "family on the device: %s (raw/sfb_calib_walk.log)\n",
                                sh == 0 ? "ok" : "MISMATCH");
                plat_report_kv_bool(ctx->rep, "calib_walk_shadow_ok", sh == 0);
                if (sh != 0) rc_exit = 1;
            }
            if (cfg.pin_ways > 0)
                plat_report_say(ctx->rep,
                    "[sfb] pin list: %ld lines, %ld..%ld per set over %ld sets "
                    "(G-P wants exactly %d over %d), %ld family lines IN the "
                    "list (must be 0) after skipping %ld of the family's %ld, "
                    "purity %.4f\n",
                    env.pin_n[cfg.rels[0]], env.pin_hist_min, env.pin_hist_max,
                    env.pin_sets, cfg.pin_ways, cfg.arena_band_k,
                    env.pin_overlap, env.pin_skipped_family,
                    env.arena_n[cfg.rels[0]], env.pin_purity);
            plat_report_say(ctx->rep, "[sfb] --calib-only: the lists are "
                            "built and verified; no cell was run\n");
            plat_report_csv_header(ctx->rep, SFB_CSV_HEADER(&cfg));
            goto out;
        }
    }

    /* ---- pressure workers ----------------------------------------------- */
    if (cfg.npcpu > 0) {
        pw = calloc((size_t)cfg.npcpu, sizeof(*pw));
        if (!pw) {
            fprintf(stderr, "REFUSED: out of memory\n");
            rc_exit = 1;
            goto out;
        }
        pctl.nworkers = (uint64_t)cfg.npcpu;
        /* GDir `shared` (ds 2026-08-21 §2.3): one 4 KiB line bitmap per
         * worker (never shared -- see hip_retire_block) plus ONE pool-wide
         * per-block covered-line counter, which is what press_cover is
         * computed from after the walk. */
        if (cfg.gdir && cfg.press_shared) {
            press_cov = calloc((size_t)cfg.extent_blocks, sizeof(*press_cov));
            press_bm  = calloc((size_t)cfg.npcpu * HI_PRESS_BM_WORDS,
                               sizeof(*press_bm));
            if (!press_cov || !press_bm) {
                fprintf(stderr, "REFUSED: out of memory (press coverage)\n");
                rc_exit = 1;
                goto out;
            }
        }
        for (int i = 0; i < cfg.npcpu; i++) {
            pw[i].ctl          = &pctl;
            /* NULL on an sfb row (see press_total above): the list is
             * published per cell, right before the pool is released. */
            pw[i].stripe       = b_press
                               ? (const char *)b_press->base
                                 + (uint64_t)i * cfg.pressure_ws_b
                               : NULL;
            pw[i].stripe_bytes = b_press ? cfg.pressure_ws_b : 0;
            /* THE WORKER'S CHUNK AND THE PACER'S PERIOD MUST BE THE SAME
             * NUMBER.  period_ns is derived from the chunk_bytes passed to
             * hip_release(), and the worker delivers w->chunk_bytes per wave;
             * a mismatch does not fail, it over- or under-delivers by exactly
             * their ratio, under the commanded label. */
            pw[i].chunk_bytes  = cfg.sfb ? HI_SFB_ALLOC_CHUNK_LINES * HI_LINE
                                         : cfg.chunk_b;
            pw[i].cpu          = cfg.pcpu[i];
            pw[i].parked       = 1;
            pw[i].cur_target   = -1;
            /* Both modes honour --press-op: `unrel` stores into its own
             * stripe, `shared` into the probe's extent at +HI_STORE_OFF. */
            pw[i].wr           = cfg.gdir ? cfg.press_wr : 0;
            if (cfg.gdir && cfg.press_shared) {
                pw[i].shared     = 1;
                pw[i].ext_base   = (char *)b_ext->base;
                pw[i].ext_blocks = cfg.extent_blocks;
                pw[i].wa         = (uint64_t)cfg.wa_blocks;
                pw[i].cur_block  = &g_cur_block;
                pw[i].tid        = i;
                pw[i].nthreads   = cfg.npcpu;
                pw[i].bm         = press_bm + (size_t)i * HI_PRESS_BM_WORDS;
                pw[i].my_lines   = hi_press_lines_for(i, cfg.npcpu);
                pw[i].cov        = press_cov;
            }
        }
        for (int i = 0; i < cfg.npcpu; i++) {
            if (pthread_create(&pw[i].thr, NULL, hip_worker_fn, &pw[i]) != 0) {
                fprintf(stderr, "REFUSED: pressure pthread_create failed\n");
                rc_exit = 1;
                goto out;
            }
            npw++;
        }
        /* Bounded on BOTH failure shapes.  A worker that never reaches the
         * ready flag at all trips the timeout (an unbounded spin here would
         * hang the rig with no message; the wait covers plat_cpu_pin_and_ramp,
         * whose ramp gives up after ~6 s).  A worker that DID reach it but
         * could not pin trips pin_err -- it would otherwise float across
         * sockets and stream against the wrong node, which is a silently
         * wrong measurement rather than a visible failure. */
        for (int i = 0; i < npw; i++) {
            double t0 = now_s();
            while (!pw[i].ready && now_s() - t0 < HI_READY_TIMEOUT_S)
                sleepf(0.001);
            if (!pw[i].ready) {
                fprintf(stderr, "REFUSED: pressure worker on cpu %d did not "
                        "become ready in %.0f s (pin failed?)\n",
                        pw[i].cpu, HI_READY_TIMEOUT_S);
                rc_exit = 1;
                goto out;
            }
            if (pw[i].pin_err) {
                fprintf(stderr, "REFUSED: pressure worker could not pin to "
                        "cpu %d (plat_cpu_pin_and_ramp failed)\n", pw[i].cpu);
                rc_exit = 1;
                goto out;
            }
        }
        printf("[pressure] %d workers on package %d\n", npw,
               cfg.victim_pkg_actual);
    }

    /* ---- the paired pressure generator (path1 v3, ds §3.4) --------------- *
     * Started ONCE, like the streaming pressure workers, and released per
     * cell.  Unlike the holder pool it has no per-cell state to rebuild: its
     * arena is its own and hi_pair_release() resets the handshake. */
    /* THE PAIR POOL IS `fwd.host`'s GENERATOR AND ONLY ITS.  An `alloc` line
     * has none, and `fwd.dev`'s reader is port 0 with a separate holder pool
     * (ds §3.4) -- starting a pair pool there would put a second, host-side
     * forwarding stream on CHA X under a device line's label. */
    /* ...WITH ONE EXCEPTION SINCE v2.1: the PIN POOL (ds §14.3).  It is the
     * same pair pool on the same cpus, aimed at the pin list instead of an
     * arena and with its consumers WRITING, and it runs on an `alloc.dev`
     * line -- the one shape the rule above excludes.  That is not a hole in
     * the rule: the pin pool is not a pressure generator at all.  It is part
     * of the CONSTRUCTION, it runs at rung 0 too, and its own cost is what the
     * `pinfit` twin subtracts. */
    if (cfg.l2f && (cfg.pin_ways > 0
                    || !(cfg.sfb && (cfg.press_sf == HI_SFB_SF_ALLOC
                                     || cfg.dev_press)))) {
        hi_pair_cfg_t qc;
        memset(&qc, 0, sizeof(qc));
        qc.npairs        = cfg.nccpu;
        qc.consumer_cpus = cfg.ccpu;
        qc.holder_cpus   = cfg.qcpu;
        qc.arena         = b_pair ? (char *)b_pair->base : NULL;
        qc.buf_bytes     = HI_PAIR_BUF_BYTES;
        qc.cover_cpu     = -1;
        if (cfg.sfb) {
            /* THE `fwd` PRESSURE.  Same pool, same handshake, same pacing --
             * the ONE change is that its lines come from an address list
             * aimed at CHA X (or the control CHA Y) instead of a contiguous
             * buffer, so every consumer read is an SF lookup that HITS on the
             * slice under test.  The list is re-aimed per cell
             * (hi_pair_set_arena); this is only the first one, and its size
             * is what the pool validates against.
             *
             * The buffer is SMALLER than the 256 KiB the path1 rows use: a
             * pair's two buffers must both be lines of the aimed list, and at
             * 256 KiB each that would be 8192 listed lines per pair -- more
             * than the arena holds.  4096 lines per buffer (256 KiB of
             * addresses spread over the pool) keeps 8 pairs inside a
             * 16384-line arena. */
            qc.arena       = NULL;
            qc.buf_bytes   = (uint64_t)(cfg.arena_lines_want
                                        / (2 * (cfg.nccpu ? cfg.nccpu : 1)))
                             * HI_LINE;
            qc.arena_lines = env_sfb_first_arena(&env, &cfg);
            qc.arena_count = (uint64_t)cfg.arena_lines_want;
            if (cfg.pin_ways > 0) {
                /* THE PIN POOL WALKS THE PIN LIST, NOT THE ARENA (ds §14.3).
                 * The arena is the DEVICE's family and port 0 owns it; a host
                 * pool reading it would forward the very lines the device is
                 * meant to be holding.
                 *
                 * P x K does not divide by 2 x npairs into a whole number of
                 * 64-line chunks -- 704 lines over 16 buffers is 44 each --
                 * and hi_pair refuses a buffer that is not a whole number of
                 * chunks (the last chunk of every pass would run off the end
                 * of the buffer into the next pair's lines).  So the chunk is
                 * the largest DIVISOR of the buffer that is still small
                 * enough to keep the pool wave-paced rather than delivering
                 * one burst per handshake. */
                uint64_t pin_n = (uint64_t)env.pin_n[cfg.rels[0]];
                uint64_t bl    = pin_n / (uint64_t)(2 * cfg.nccpu);
                uint64_t ch    = HI_SFB_PAIR_CHUNK_LINES;
                if (bl == 0) {
                    fprintf(stderr, "REFUSED: the pin list (%llu lines) is "
                            "shorter than the %d buffers the %d pairs need\n",
                            (unsigned long long)pin_n, 2 * cfg.nccpu,
                            cfg.nccpu);
                    rc_exit = 1;
                    goto out;
                }
                if (ch > bl) ch = bl;
                while (ch > 1 && (bl % ch || bl / ch < 4)) ch--;
                env.pin_buf_lines   = bl;
                env.pin_chunk_lines = ch;
                qc.arena_lines = env.pin[cfg.rels[0]];
                qc.arena_count = pin_n;
                qc.buf_bytes   = bl * HI_LINE;
                qc.chunk_bytes = ch * HI_LINE;
            }
            else
                /* See HI_SFB_PAIR_CHUNK_LINES: --chunk-bytes (64 KiB) would be
                 * the WHOLE 1024-line buffer, i.e. one wave per handshake, and
                 * the pressure would arrive as one burst per buffer swap
                 * instead of as the continuous load this experiment is
                 * about.  (The pin pool above sizes its own, because P x K
                 * does not divide by 64.) */
                qc.chunk_bytes = HI_SFB_PAIR_CHUNK_LINES * HI_LINE;
        }
        if (cfg.ldir && cfg.press_shared) {
            /* The shared shape (ds 2026-08-21-ldir §3.4): consumers draw
             * from the probe's lead window, no pair-holders, one retire
             * thread.  The pair-holder cpus stay parsed and validated (the
             * row names them) but no thread is placed on them. */
            /* holder_cpus STAY: hi_pair spawns parked spinners on them so
             * the active-core population equals pair mode's (hi_pair.h;
             * 2026-08-21: idle pair-holder cores let the probe core turbo
             * higher and moved rung 0 by 2.3 ns). */
            qc.arena         = NULL;
            qc.buf_bytes     = 0;
            qc.shared_extent = (char *)b_ext->base;
            qc.shared_blocks = cfg.extent_blocks;
            qc.shared_wa     = (uint64_t)cfg.wa_blocks;
            qc.shared_cur    = &g_cur_block;
            qc.cover_cpu     = cfg.cover_cpu;
        }
        /* The consumer's pacing unit is --chunk-bytes, the same knob the
         * streaming pool uses, so one rung means the same burst shape in
         * both families -- EXCEPT on an sfb row, which set its own above and
         * must not have it overwritten here. */
        if (!cfg.sfb) qc.chunk_bytes = cfg.chunk_b;
        qc.pin_freq      = 1;
        if (hi_pair_start(&pairp, &qc) != 0) {
            fprintf(stderr, "REFUSED: the pair pool failed to start\n");
            rc_exit = 1;
            goto out;
        }
        pair_up = 1;
        if (cfg.ldir && cfg.press_shared)
            printf("[pair] shared: %d consumers on package %d over the probe's "
                   "lead window (Wa=%d blocks), retire thread on cpu %d, "
                   "%d parked spinners on the pair-holder cpus, chunk %llu "
                   "KiB\n", cfg.nccpu, plat_cpu_pkg(cfg.ccpu[0]),
                   cfg.wa_blocks, cfg.cover_cpu, cfg.nqcpu,
                   (unsigned long long)(cfg.chunk_b >> 10));
        else if (cfg.pin_ways > 0)
            printf("[pin] %d pairs, %ld lines, %d per set over %ld sets, "
                   "%llu lines per buffer, chunk %llu lines, %.2f GiB/s, "
                   "consumers on package %d / holders on package %d\n",
                   cfg.nccpu, env.pin_n[cfg.rels[0]], cfg.pin_ways,
                   env.pin_sets,
                   (unsigned long long)env.pin_buf_lines,
                   (unsigned long long)env.pin_chunk_lines, cfg.pin_gib_s,
                   plat_cpu_pkg(cfg.ccpu[0]), plat_cpu_pkg(cfg.qcpu[0]));
        else
            printf("[pair] %d pairs, %llu KiB per buffer, chunk %llu KiB, "
                   "consumers on package %d / holders on package %d\n",
                   cfg.nccpu, (unsigned long long)(HI_PAIR_BUF_BYTES >> 10),
                   (unsigned long long)(cfg.chunk_b >> 10),
                   plat_cpu_pkg(cfg.ccpu[0]), plat_cpu_pkg(cfg.qcpu[0]));
    }

    /* ---- the victim thread ---------------------------------------------- */
    {
        /* The sample buffer.  A single-pass extent bounds itself -- the walk
         * stops when the chain runs out -- but an sfb ring WRAPS, so its
         * sample count is bounded by the CLOCK instead: (warmup + window) at
         * the fastest a forward could possibly be answered.  15 ns per line
         * is comfortably below the ~50 ns floor a cache-to-cache forward has
         * on this part, so the buffer cannot fill before the window ends
         * (a full buffer would set HI_GATE_FEW_SAMPLES and truncate the
         * window silently otherwise). */
        uint64_t nmax = cfg.sfb
            ? (uint64_t)((cfg.warmup_s + cfg.window_s) / (15e-9 * (double)cfg.hops)) + 8
            : cfg.extent_b / (HI_LINE * (uint64_t)cfg.hops) + 8;
        if (nmax < HI_MIN_SAMPLE_SLOTS) nmax = HI_MIN_SAMPLE_SLOTS;
        memset(&g_victim, 0, sizeof(g_victim));
        g_victim.cpu        = cfg.victim_cpu;
        g_victim.ring       = (void *const *)b_ring->base;
        g_victim.ring_slots = cfg.ring_slots;
        g_victim.ext        = (char *)b_ext->base;
        /* cfg.extent_b, NOT b_ext->bytes: the pool's extent_blocks is
         * derived from cfg.extent_b, and the two agree today only because
         * bw_alloc happens not to round a 2 MiB-multiple request up.  One
         * source for both. */
        g_victim.ext_bytes  = cfg.extent_b;
        g_victim.ext_blocks = cfg.extent_blocks;
        g_victim.hops       = (unsigned)cfg.hops;
        g_victim.wr         = cfg.probe_write;      /* E8a */
        g_victim.nmax       = nmax;
        if (cfg.sfb) {
            g_victim.list       = env.sfb_ring;
            g_victim.list_lines = (uint64_t)env.ring_n;
            g_victim.list_block = (uint64_t)cfg.ring_block;
        }
        g_victim.dur_s      = cfg.solo_s;
        g_victim.ticks      = calloc(nmax, sizeof(uint64_t));
        g_victim.blk        = calloc(nmax, sizeof(uint32_t));
        if (!g_victim.ticks || !g_victim.blk) {
            fprintf(stderr, "REFUSED: sample buffer allocation failed\n");
            rc_exit = 1;
            goto out;
        }
        /* A DEVICE ROW HAS NO HOST VICTIM THREAD.  Its --victim-cpu is the
         * BSTAT poller's core, and a parked victim thread spinning on the
         * same core time-slices the poller: measured 2026-08-23, the cursor
         * then jumped by up to 20 blocks (one 7 ms window) 387 times per
         * cell and the holder pool overran 28 % of the blocks. */
        if (cfg.sfb_dev) {
            printf("[victim] device row: no host chase thread; the poller runs on "
                   "cpu %d\n", cfg.victim_cpu);
            goto victim_started;
        }
        if (pthread_create(&g_victim.thr, NULL, hi_victim_fn, &g_victim) != 0) {
            fprintf(stderr, "REFUSED: victim pthread_create failed\n");
            rc_exit = 1;
            goto out;
        }
        victim_up = 1;
        {
            double t0 = now_s();
            while (!g_victim.ready && now_s() - t0 < HI_READY_TIMEOUT_S)
                sleepf(0.001);
            if (!g_victim.ready) {
                fprintf(stderr, "REFUSED: victim thread on cpu %d did not "
                        "become ready in %.0f s (pin failed?)\n",
                        cfg.victim_cpu, HI_READY_TIMEOUT_S);
                rc_exit = 1;
                goto out;
            }
            if (g_victim.pin_err) {
                fprintf(stderr, "REFUSED: victim thread could not pin to "
                        "cpu %d (plat_cpu_pin_and_ramp failed); an unpinned "
                        "victim measures the wrong socket\n", cfg.victim_cpu);
                rc_exit = 1;
                goto out;
            }
        }
        printf("[victim] cpu %d, ramp floor %llu ns, %llu sample slots\n",
               cfg.victim_cpu,
               (unsigned long long)host_tsc_to_ns(g_victim.ramp_floor_ticks),
               (unsigned long long)nmax);
victim_started:;
    }

    /* ---- counters (plan Task 7, ds §6) ----------------------------------- *
     * A failed open is a WARNING, never fatal (decision 1): the run
     * continues and that cell's columns stay EMPTY, never a measured zero.
     * bw_imc_open(mem_node) fails CLEANLY for --row h_hdm -- cfg.mem_node is
     * the device's HDM NUMA node there (from hdm_discover), which matches no
     * host package, so imc_box_cpu_for_socket() finds no cpu and bw_imc_open
     * returns NULL. That IS ds §6's "the iMC witness does not apply to
     * h_hdm" -- no row-specific branch needed here. */
    /* ds §5 G1's counter.  Per-CORE, on the probe cpu only, so it belongs to
     * the probe and to nothing else on the box.  A failed open is a WARNING
     * like every other counter here -- the columns stay empty -- but on a
     * path1 v3 `none` cell that also sets HI_GATE_NO_FORWARD, because a row
     * whose forwarding cannot be witnessed has not proven what it claims. */
    if (cfg.l2f && cfg.vcore_set >= 0) {
        vcore = bw_vcore_open_set(cfg.victim_cpu, cfg.vcore_set);
        if (!vcore)
            fprintf(stderr, "[warn] bw_vcore_open_set(cpu %d, set %d) failed "
                    "-- the forwarding witness (ds §5 G1) cannot be computed "
                    "and every `none` cell will gate\n",
                    cfg.victim_cpu, cfg.vcore_set);
        plat_report_kv_bool(ctx->rep, "vcore_witness", vcore != NULL);
        plat_report_kv(ctx->rep, "vcore_set", "%s",
                       vcore_set_name(cfg.vcore_set));
        plat_report_kv(ctx->rep, "vcore_set_override", "%s", cfg.vcore_set_s);
        /* G1 is judgeable only when the core counters ARE the forward
         * witness.  `offcore` swaps in the DEMAND_DATA_RD residency pair and
         * `rfo` (E8a) the DEMAND_RFO one; under either, fwd_* are not the
         * fwd witness and the run must say so rather than let a reader take
         * a zero for a measurement. */
        plat_report_kv_bool(ctx->rep, "g1_judged",
                            cfg.vcore_set != BW_VCORE_SET_OFFCORE
                            && cfg.vcore_set != BW_VCORE_SET_RFO);
    }
    /* ldir: the consumer cores' load-level split (env_t.press_lvl). */
    if (cfg.ldir) {
        press_lvl = bw_core_pend_open_set(cfg.ccpu, cfg.nccpu,
                                          BW_VCORE_SET_LEVELS);
        if (!press_lvl)
            fprintf(stderr, "[warn] bw_core_pend_open_set(LEVELS) on the "
                    "consumer cpus failed -- the pressure self-hit fraction "
                    "cannot be reported\n");
        plat_report_kv_bool(ctx->rep, "press_level_witness", press_lvl != NULL);
    }
    imc = bw_imc_open(cfg.mem_node);
    if (!imc)
        fprintf(stderr, "[warn] bw_imc_open(node %d) failed -- imc_rd_gib/"
                "imc_wr_gib will be empty%s\n", cfg.mem_node,
                !hi_row_is_dram(cfg.row)
                    ? " (expected: the iMC does not see HDM traffic, ds §6)"
                    : "");
    /* NOT ON AN sfb ROW.  The sampler programs every CHA box, and so does the
     * plat_cha_t handle those rows opened above -- two instruments cannot own
     * one set of counters.  The sfb rows fill the same s0_e* / s1_e* columns
     * from plat_cha_sum() over their own snapshot, so the CSV shape is
     * unchanged; only the reader is. */
    if (!cfg.sfb) {
        plat_cha_sampler_cfg_t sc;
        memset(&sc, 0, sizeof(sc));
        /* Any online cpu of each package addresses that package's CHA MSR
         * space (plat_pmon_sampler.h: core_s0/core_s1 are "the cpu to open
         * /dev/cpu/N/msr against", nothing more), and neither cpu needs to be
         * a thread this run uses.  Both come from the package lookup on
         * purpose: the s0_eN / s1_eN CSV columns then mean LITERAL socket 0
         * and socket 1 on every row, including h_s0dram where the victim sits
         * on s0.  Reading cfg.victim_cpu here would have made s1_eN silently
         * become socket 0 on that row -- and s1_e1 is the h_hdm witness. */
        sc.core_s0     = plat_cpu_first_of_pkg(0);
        sc.core_s1     = plat_cpu_first_of_pkg(1);
        sc.interval_ms = 60000;   /* longer than any window: the background
                                    * thread never ticks, read_now() is the
                                    * only accessor (plat_pmon_sampler.h) */
        const plat_cha_sampler_evt_t *ev =
            (const plat_cha_sampler_evt_t *)BW_PMON_GROUPS[cfg.cha_gid];
        cha = plat_cha_sampler_start_ex(&sc, ev, PLAT_CHA_SAMPLER_MAX_EVENTS);
        if (!cha)
            fprintf(stderr, "[warn] cha sampler failed -- s0_e0..s1_e3 will "
                    "be empty\n");
        else
            printf("[cha] group %s: %s / %s / %s / %s\n", cfg.cha_group,
                   bw_pmon_slot_name(cfg.cha_gid, 0),
                   bw_pmon_slot_name(cfg.cha_gid, 1),
                   bw_pmon_slot_name(cfg.cha_gid, 2),
                   bw_pmon_slot_name(cfg.cha_gid, 3));
    }

    /* ---- the manifest --------------------------------------------------- */
    plat_report_kv_int(ctx->rep, "schema_version",
                       cfg.sfb                ? HI_SCHEMA5_VERSION
                     : (cfg.gdir || cfg.ldir) ? HI_SCHEMA3_VERSION
                                              : HI_SCHEMA_VERSION);
    plat_report_kv(ctx->rep, "experiment", "home_interference");
    plat_report_kv(ctx->rep, "started_utc", "%s", started_utc);
    plat_report_kv(ctx->rep, "finished_utc", "null");
    plat_report_kv_int(ctx->rep, "mem_node", cfg.mem_node);
    plat_report_kv_int(ctx->rep, "extent_blocks", (long long)cfg.extent_blocks);
    plat_report_kv_int(ctx->rep, "ring_slots", (long long)cfg.ring_slots);
    plat_report_kv_int(ctx->rep, "cells_planned", ncells);
    plat_report_kv_int(ctx->rep, "pressure_workers", npw);
    plat_report_kv_int(ctx->rep, "interf_cpus_given", cfg.nicpu);
    plat_report_kv_int(ctx->rep, "prefetch_cpus", g_pf_n);
    plat_report_kv(ctx->rep, "prefetch_0x1a4_disabled", "0x%llx",
                   (unsigned long long)g_pf_disabled);
    if (g_pf_n)
        plat_report_kv(ctx->rep, "prefetch_0x1a4_restore", "0x%llx",
                       (unsigned long long)g_pf_orig[0]);
    else
        plat_report_kv(ctx->rep, "prefetch_0x1a4_restore", "none");
    plat_report_kv_bool(ctx->rep, "clflushopt", hi_flush_opt);
    plat_report_kv_dbl(ctx->rep, "victim_ramp_floor_ns",
                       host_tsc_to_ns(g_victim.ramp_floor_ticks));
    plat_report_kv_int(ctx->rep, "ring_pa0", (long long)b_ring->chunks[0].phys);
    plat_report_kv_int(ctx->rep, "extent_pa0", (long long)b_ext->chunks[0].phys);
    plat_report_kv_int(ctx->rep, "extent_nchunks", b_ext->nchunks);
    plat_report_kv(ctx->rep, "cha_group", "%s", cfg.cha_group);
    plat_report_kv_bool(ctx->rep, "imc_witness", imc != NULL);
    plat_report_kv_bool(ctx->rep, "cha_witness", cha != NULL);
    plat_report_kv_int(ctx->rep, "l2f_row", cfg.l2f);
    if (cfg.l2f) {
        plat_report_kv(ctx->rep, "holder_cpus", "%s", cfg.holder_cpus);
        plat_report_kv(ctx->rep, "pair_cpus", "%s", cfg.pair_cpus);
        plat_report_kv_int(ctx->rep, "holder_threads", cfg.nhcpu);
        plat_report_kv_int(ctx->rep, "pair_count", cfg.nccpu);
        plat_report_kv_dbl(ctx->rep, "holder_share_kib", cfg.holder_share_kib);
        plat_report_kv_int(ctx->rep, "pair_buf_bytes",
                           (long long)HI_PAIR_BUF_BYTES);
        plat_report_kv_int(ctx->rep, "interf_chunk_lines",
                           cfg.interf_chunk_lines);
        plat_report_kv_dbl(ctx->rep, "gate_fwd_per_hop_min",
                           HI_FWD_PER_HOP_MIN);
        plat_report_kv_dbl(ctx->rep, "gate_rep_spread_max",
                           HI_REP_SPREAD_MAX);
    }

    /* SCHEMA 3 for the gdir_* rows, schema 2 for everything else -- the two
     * headers describe different column sets, and schema_version (column 0)
     * is how a reader tells them apart (hi_plan.h). */
    plat_report_csv_header(ctx->rep,
                           cfg.sfb                ? SFB_CSV_HEADER(&cfg)
                         : (cfg.gdir || cfg.ldir) ? HI_CSV3_HEADER
                                                  : HI_CSV_HEADER);

    env.ctx   = ctx;
    env.cfg   = &cfg;
    env.ring  = b_ring;
    env.ext   = b_ext;
    env.unrel = b_unrel;
    env.press = b_press;
    env.pctl  = &pctl;
    env.pw    = pw;
    env.npw   = npw;
    env.press_cov = press_cov;
    env.imc   = imc;
    env.cha   = cha;
    env.pair  = pair_up ? &pairp : NULL;
    env.vcore = vcore;
    env.press_lvl = press_lvl;
    {
        /* run_id = basename(out_dir).  Strip trailing slashes off a LOCAL copy
         * first: "--out-dir log/hi/run1/" is a perfectly ordinary way to type
         * it, and basename-after-last-slash on that yields the empty string --
         * which would land in the run_id column of every row of result.csv. */
        char d[512];
        snprintf(d, sizeof(d), "%s", ctx->out_dir);
        size_t dn = strlen(d);
        while (dn > 1 && d[dn - 1] == '/') d[--dn] = '\0';
        const char *slash = strrchr(d, '/');
        snprintf(env.run_id, sizeof(env.run_id), "%s", slash ? slash + 1 : d);
    }

    /* ---- the sweep ------------------------------------------------------ */
    cell_p50   = calloc((size_t)(ncells > 0 ? ncells : 1), sizeof(*cell_p50));
    cell_cover = calloc((size_t)(ncells > 0 ? ncells : 1), sizeof(*cell_cover));
    if (!cell_p50 || !cell_cover) {
        fprintf(stderr, "REFUSED: out of memory\n");
        rc_exit = 1;
        goto out;
    }
    if (cfg.sfb) {
        int      fails = 0;
        int      g2_cells = 0;
        uint32_t gate_or = 0;
        for (int i = 0; i < n_sfb; i++) {
            uint32_t gate = 0;
            int rc = sfb_run_cell(&env, &sfb_cells[i], &gate, &cell_p50[i]);
            gate_or |= gate;
            if (gate & HI_GATE_HOLDER_LATE) g2_cells++;
            if (rc == 2) {
                fprintf(stderr, "[sweep] ABORT: the probe timed out on cell "
                        "%d -- its go/done handshake is desynchronized and "
                        "every later cell would record the wrong phase\n",
                        sfb_cells[i].cell_seq);
                cells_failed++;
                rc_exit = 4;
                break;
            }
            if (rc) {
                fails++;
                cells_failed++;
                fprintf(stderr, "[sweep] cell %d failed (%d in a row)\n",
                        sfb_cells[i].cell_seq, fails);
                if (fails >= 3) {
                    fprintf(stderr, "[sweep] ABORT: 3 consecutive cell "
                            "failures\n");
                    rc_exit = 2;
                    break;
                }
            } else {
                fails = 0;
                cells_completed++;
            }
        }
        plat_report_kv_int(ctx->rep, "cells_completed", cells_completed);
        plat_report_kv_int(ctx->rep, "cells_failed", cells_failed);
        /* G13 IS NOT WRITTEN HERE.  exp_init() owns `sample_capture` and
         * writes it as a STRING ("on", "off:disk-low", ...), and exp_finish()
         * owns `samples_dropped`; plat_report_kv_* REPLACES a key, so writing
         * a bool over that string would leave a manifest whose G13 field
         * reads `true` -- which extract_sfb.py (`cap != "on"`) and
         * check_sfb.py would both treat as a REFUSED run.  The gate bit on
         * each cell is this file's half of G13; the manifest half is theirs.
         *
         * What is worth saying here is the WARNING, once, at the end. */
        if (!plat_samples_armed() || plat_samples_dropped())
            plat_report_say(ctx->rep,
                "[G13] the sample sink was not armed, or it dropped records "
                "(dropped=%llu) -- extract_sfb.py will REFUSE this run, "
                "because the figure's p25/p75 are sample-level quantiles and "
                "have no substitute\n",
                (unsigned long long)plat_samples_dropped());
        if (rc_exit == 0)
            plat_report_say(ctx->rep, "[sweep] done: %d cells\n", n_sfb);
        /* The v2.3 census's human-readable table (ds §7). Printed even when
         * the sweep ended badly: a partial census is still the only place the
         * finished cells' counters are legible without a script. */
        if (env.summ) sfb_print_pass_summary(ctx, &cfg, env.summ);
        /* G2's run-level cap (ds §5.3, amended 2026-08-23; the reasoning and
         * the two measured populations are in hi_sfb.h at
         * HI_SFB_GATE_CELL_VOID).  Reported ALWAYS, not only under --strict,
         * so a run that voided cells says so in its own manifest. */
        plat_report_kv_int(ctx->rep, "g2_void_cells", g2_cells);
        int g2_max = (int)(HI_SFB_G2_MAX_FRAC * (double)n_sfb);
        if (g2_cells > 0)
            plat_report_say(ctx->rep,
                "[G2] %d of %d cells (%.2f %%) entered a ring block the "
                "holders had not swept; they carry gate 0x%x and "
                "extract_sfb.py drops them.  The run-level cap is %.0f %% "
                "(%d cells)\n", g2_cells, n_sfb,
                100.0 * (double)g2_cells / (double)n_sfb,
                (unsigned)HI_GATE_HOLDER_LATE, 100.0 * HI_SFB_G2_MAX_FRAC,
                g2_max);
        /* --strict, with the same rule as every other family here: SATURATED
         * alone is an ordinary ladder endpoint (a generator that cannot reach
         * its rung has hit a physical ceiling, and the x axis is the ACHIEVED
         * rate), and every other bit means a cell's numbers cannot be
         * trusted -- except G2, which voids ITS OWN cell and is fatal only
         * above the rate cap above. */
        uint32_t sfb_fatal = gate_or
                           & ~(uint32_t)HI_SFB_GATE_FORGIVEN
                           & ~(uint32_t)HI_SFB_GATE_CELL_VOID;
        if (cfg.strict && g2_cells > g2_max) {
            fprintf(stderr, "[strict] G2 voided %d of %d cells (%.2f %%), "
                    "over the %.0f %% cap -- that is holder starvation, not a "
                    "transient; see ds §5.3\n", g2_cells, n_sfb,
                    100.0 * (double)g2_cells / (double)n_sfb,
                    100.0 * HI_SFB_G2_MAX_FRAC);
            sfb_fatal |= (uint32_t)HI_GATE_HOLDER_LATE;
        }
        if (cfg.strict && sfb_fatal) {
            fprintf(stderr, "[strict] gate bits set across the sweep: 0x%x\n",
                    sfb_fatal);
            if (rc_exit == 0) rc_exit = 3;
        }
    } else {
        int      fails = 0;
        uint32_t gate_or = 0;
        for (int i = 0; i < ncells; i++) {
            uint32_t gate = 0;
            cell_cover[i] = -1.0;
            int rc = run_cell(&env, &cells[i], &gate, &cell_p50[i],
                              &cell_cover[i]);
            gate_or |= gate;
            if (rc == 2) {
                /* A victim timeout desynchronizes the go/done handshake, so
                 * every later cell would sample the wrong phase and still
                 * write a plausible row.  Stop now. */
                fprintf(stderr, "[sweep] ABORT: victim timed out on cell %d — "
                        "the victim handshake is desynchronized, later cells "
                        "would record the wrong phase\n", cells[i].cell_seq);
                cells_failed++;
                rc_exit = 4;
                break;
            }
            if (rc) {
                fails++;
                cells_failed++;
                fprintf(stderr, "[sweep] cell %d failed (%d in a row)\n",
                        cells[i].cell_seq, fails);
                if (fails >= 3) {
                    fprintf(stderr, "[sweep] ABORT: 3 consecutive cell "
                            "failures\n");
                    rc_exit = 2;
                    break;
                }
            } else {
                fails = 0;
                cells_completed++;
            }
        }
        plat_report_kv_int(ctx->rep, "cells_completed", cells_completed);
        plat_report_kv_int(ctx->rep, "cells_failed", cells_failed);
        if (rc_exit == 0)
            plat_report_say(ctx->rep, "[sweep] done: %d cells\n", ncells);
        /* ds §5 G5, over whatever the sweep completed. */
        if (cfg.l2f)
            g5_bad = hi_spread_check(ctx, cells, cell_p50, ncells);
        plat_report_kv_int(ctx->rep, "g5_spread_failures", g5_bad);
        /* ds 2026-08-21-ldir §5 G4, the monotonic half, `shared` only. */
        if (cfg.ldir && cfg.press_shared)
            g4_bad = hi_cover_order_check(ctx, cells, cell_cover, ncells);
        if (cfg.ldir)
            plat_report_kv_int(ctx->rep, "g4_order_failures", g4_bad);
        /* --strict: SATURATED alone is the expected shape at a high behind
         * target (ds §2's physical-limit paragraph); every other bit,
         * PARK_TIMEOUT included, means a cell's numbers cannot be trusted. */
        if (cfg.strict && (gate_or & ~(uint32_t)HI_SFB_GATE_FORGIVEN)) {
            fprintf(stderr, "[strict] gate bits set across the sweep: 0x%x\n",
                    gate_or & ~(uint32_t)HI_SFB_GATE_FORGIVEN);
            if (rc_exit == 0) rc_exit = 3;
        }
        /* G5 is not a gate BIT (it has no cell to live on), so --strict has
         * to test it separately or the ds §5 list would be four gates, not
         * five. */
        /* ldir rows: G5 is REPORTED only (plan D6) -- ds 2026-08-21-ldir §5
         * has no rep-spread gate, and `shared` widens the distribution by
         * design (H3). */
        if (cfg.strict && g5_bad && !cfg.ldir) {
            fprintf(stderr, "[strict] %d triple(s) failed the G5 rep-spread "
                    "check (max/min > %.2f)\n", g5_bad, HI_REP_SPREAD_MAX);
            if (rc_exit == 0) rc_exit = 3;
        }
        if (cfg.strict && g4_bad) {
            fprintf(stderr, "[strict] %d step(s) failed the G4 cover-order "
                    "check (press_cover fell by more than %.2f)\n",
                    g4_bad, HI_COVER_ORDER_TOL);
            if (rc_exit == 0) rc_exit = 3;
        }
    }

out:
    /* THE MONITOR'S ABSOLUTE COUNTS, before it is stopped.  A run whose CLST
     * columns are all zero has two very different explanations -- the host
     * really never invalidated the device, or the monitor captured nothing at
     * all -- and total_frames tells them apart in one number.  The device's
     * OWN installs (I -> E as it fills its family) are state changes too, so a
     * live monitor on a device run cannot report zero frames. */
    if (env.clst) {
        clst_mon_counts_t cf;
        clst_mon_counts(env.clst, &cf);
        printf("[clst] run totals: frames %llu | host_events %llu "
               "(valid->I %llu, S->I %llu) | dev_events %llu (I->S %llu, "
               "valid->I %llu) | imprecise %llu | h2d snoops %llu\n",
               (unsigned long long)cf.total_frames,
               (unsigned long long)cf.host_events,
               (unsigned long long)cf.host_valid_to_i,
               (unsigned long long)cf.host_s_to_i,
               (unsigned long long)cf.dev_events,
               (unsigned long long)cf.dev_i_to_s,
               (unsigned long long)cf.dev_valid_to_i,
               (unsigned long long)cf.imprecise_ip,
               (unsigned long long)clst_mon_snoops(env.clst));
        plat_report_kv_int(ctx->rep, "clst_total_frames", (long long)cf.total_frames);
        plat_report_kv_int(ctx->rep, "clst_host_events", (long long)cf.host_events);
        plat_report_kv_int(ctx->rep, "clst_host_valid_to_i", (long long)cf.host_valid_to_i);
        plat_report_kv_int(ctx->rep, "clst_dev_events", (long long)cf.dev_events);
        plat_report_kv_int(ctx->rep, "clst_selftest_v2i", env.clst_selftest);
        /* G18b: cells whose per-cell re-arm did not go through.  MUST be 0 --
         * anything else means the monitor's zeros are "no capture". */
        plat_report_kv_int(ctx->rep, "clst_rearm_fail", env.clst_rearm_fail);
        if (env.clst_rearm_fail)
            fprintf(stderr, "[warn] G18b: the CLST monitor's per-cell re-arm "
                    "failed on %d cell(s).  Their CLST columns are NOT \"no "
                    "snoops\" -- the rings were never cleared.  gate bit "
                    "0x%x\n", env.clst_rearm_fail, (unsigned)HI_SFB_GATE_CLST);
        clst_mon_stop(env.clst);
        env.clst = NULL;
        if (env.clst_mem_ok) { avmm_mem_close(&env.clst_mem); env.clst_mem_ok = 0; }
    }
    if (env.dev) { hi_dev_close(env.dev); env.dev = NULL; }
    if (victim_up) {
        /* The thread parks itself with go == 0 after every command, so quit
         * alone is enough to end it -- and it must NOT be paired with go=1,
         * which would send it into another (uninitialised) command instead. */
        g_victim.quit = 1;
        pthread_join(g_victim.thr, NULL);
    }
    hip_park(&pctl, pw, npw);
    hip_quit(&pctl, pw, npw);
    if (pair_up) { hi_pair_park(&pairp); hi_pair_stop(&pairp); }
    free(pw);
    free(press_cov);
    free(press_bm);
    free(cell_p50);
    free(g_victim.ticks);
    free(g_victim.blk);
    free(cells);
    if (vcore) bw_vcore_close(vcore);
    if (press_lvl) bw_core_pend_close(press_lvl);
    free(cell_cover);
    free(sfb_cells);
    free(env.summ);
    free(env.sfb_ring);
    for (int i = 0; i < HI_SFB_NREL; i++) free(env.arena[i]);
    bw_free(b_sfb);
    bw_free(b_pair);
    bw_free(b_press);
    bw_free(b_unrel);
    bw_free(b_ext);
    bw_free(b_ring);
    /* Counters (plan Task 7): stop the sampler and close the iMC fds first
     * (plat_cha_sampler_stop() freezes the global PMON bit on its own way
     * out), then clear that freeze bit -- but ONLY if this run actually
     * opened a counter.  unfreeze_pmon() -> pmon_freeze_all() is an
     * UNCONDITIONAL read-modify-write WRMSR on cpu 0 and cpu 32
     * (plat_msr.c), not a conditional clear-if-set: calling it on every one
     * of the ~28 early REFUSED `goto out;` sites above (most reachable with
     * no counter ever opened, several reachable even under --dry-run before
     * its early return) would perform a REAL MSR write on a bad-argument
     * exit -- a hardware touch on a path that must never make one, on a rig
     * with a live concurrent campaign.  This is NOT the donor's placement
     * (host_bw_lat_probe.c calls it unconditionally, but only from its
     * `sweep_done:` success label at :1701-1704 -- every one of ITS early
     * REFUSED sites jumps to a SEPARATE `out:` at :1708 that skips the call
     * entirely). Gating on cha/imc reproduces that same "only after we
     * opened something" property with this file's single shared `out:`
     * label. */
    if (cha || imc || chah) {
        if (cha) plat_cha_sampler_stop(cha);
        if (imc) bw_imc_close(imc);
        /* plat_cha_close() also restores the uncore ratio it pinned; this
         * file pins the uncore itself (plat_uncore_pin_all), so the handle is
         * only closed, and the freeze bit is cleared below like every other
         * counter path here. */
        if (chah) plat_cha_close(chah);
        unfreeze_pmon();
    }
    hi_prefetch_restore_all();
    utc_now(finished_utc, sizeof(finished_utc));
    plat_report_kv(ctx->rep, "finished_utc", "%s", finished_utc);
    {
        int fin = exp_finish(ctx);
        return rc_exit ? rc_exit : fin;
    }
}
