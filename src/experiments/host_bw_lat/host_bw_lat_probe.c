/**
 * File: src/experiments/host_bw_lat/host_bw_lat_probe.c
 * Author: Peichen Guo
 * Description:
 *   Host DRAM bandwidth-latency knee probe.  Experiment plan:
 *   doc/specs/2026-08-14-host-bw-lat-knee-queue-plan.zh.md
 *
 *   WHAT IT MEASURES.  A pinned dependent-read latency victim on the device
 *   socket measures serialized DRAM read latency (a shuffled pointer chase
 *   over a ring larger than the socket LLC) while N paced pressure workers
 *   walk a huge same-socket working set at a commanded aggregate bandwidth.
 *   The published figure is the plan's target: x = ACHIEVED host DRAM read
 *   bandwidth (never the CLI target — each cell measures
 *   pressure_completed_bytes / window_seconds with 100 ms short-bin COV),
 *   y = loaded minus matched-solo latency of the chase.
 *
 *   THE X AXIS IS MEASURED.  The sweep commands targets, but the plot uses
 *   achieved_bw_gib_s.  A cell whose achieved bandwidth is within 3 % of the
 *   target is a clean point; one that cannot reach the target is marked
 *   saturated_target (still valid, still plotted on achieved); one that
 *   overshoots is a pacing failure and rejected.  Unpaced cells (target -1)
 *   run the workers at full throttle.
 *
 *   THE VICTIM.  A pointer chase over a random full-cycle affine permutation
 *   ring (slot i holds the address of slot f(i), f(i) = (a*i+b) mod n, a
 *   random odd ≡ 1 mod 4, b random odd — Hull-Dobell: one cycle of length n).
 *   The random a makes the walk pseudo-random: with a fixed a = n/4+1 the
 *   affine powers collapse (a^j ≡ 1 + j*n/4 mod n) and the union of all
 *   samples stays ~63 MiB — LLC-resident, never a DRAM probe; with a random
 *   a the union covers ~86% of the ring.  Ring size must be a power of two
 *   and is larger than the socket LLC, so the chase is a DRAM queue probe,
 *   not an L1 hit.  Per-cell the victim collects at least --samples samples
 *   of --hops dependent loads and reports the p50/p95/p99/mean distribution.
 *   The solo cells bracket the iMC CAS and CHA TOR counters, and a
 *   cas-per-hop figure near 1.0 is the "the victim really reached DRAM"
 *   witness (a shallow chase would show ~0).
 *
 *   THE CELL SEQUENCE (plan section 6).  Every target carries its own
 *   matched baseline: solo_before (pressure parked), warmup + co-run window
 *   (pressure released, victim + 100 ms bandwidth bins + counters), then
 *   recovery_after (pressure parked again).  delta_p50 = co - median(solo).
 *   A cell is invalid if overlap < 0.98, short-bin COV > 3 %, the target
 *   overshoots, recovery does not close, or the victim shows no DRAM traffic.
 *
 *   OUTPUT (plan section 9): manifest.json, result.csv (one row per
 *   rep x target co-run cell; the plan's column set plus window_s and
 *   solo_cas_per_hop), raw/<cell>.log.  The plot pipeline is
 *   python/experiments/host_bw_lat/plot_bw_lat.py; the published figures go
 *   to doc/writing/plots/host_bw_lat_queue/ (plan section 11).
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
#include <signal.h>
#include <unistd.h>

#include <pthread.h>
#include <immintrin.h>

#include "exp.h"
#include "platform/plat_cpu.h"
#include "platform/plat_msr.h"
#include "platform/plat_ops.h"
#include "platform/plat_pmon_imc.h"
#include "platform/plat_pmon_sampler.h"
#include "platform/plat_samples.h"
#include "platform/plat_stats.h"
#include "platform/plat_timer.h"
#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_pmon.h"
#include "../home_interference/hi_interf.h"
#include "../home_interference/hi_flush.h"
#include "../home_interference/hi_chain.h"
#include "../home_interference/hi_plan.h"
/* The THREAD LADDER's three imports (ds 2026-09-03 host-selfload-threads §3.1).
 * plat_addr_map + plat_walk turn "CHA X" into an enumerable coset of one
 * 1 GiB window; cha_sieve is the per-line CHA witness that proves it, line by
 * line, on the real machine.  All three are already in the repo and none of
 * them is re-implemented here -- a second slice enumerator that disagrees with
 * the table it was fitted from is the bug plat_addr_map.h's header describes. */
#include "platform/plat_addr_map.h"
#include "platform/plat_walk.h"
#include "coherence/cha_sieve.h"
#include "hbl_fam.h"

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
/* ---- the THREAD LADDER (ds 2026-09-03 host-selfload-threads) --------------
 *
 * The pacer is gone: bandwidth is set by HOW MANY pressure threads run flat
 * out, and the probe runs the SAME kernel serialized one line at a time.  Two
 * modes now share this file; `--targets` is byte-for-byte what it was and is
 * kept so every earlier run reproduces (ds §9 item 9). */
#define HBL_LADDER_TARGET    0
#define HBL_LADDER_THREADS   1
#define HBL_MAX_RUNGS        64
/* The burst probe's k list (ds 2026-09-04 s4.1).  32 is far past any list
 * the campaign plans; the cap exists so a typo cannot allocate a window per
 * value forever.  HBL_BURST_K_MAX bounds one burst: 512 lines is 32 KiB of
 * streaming stores between two fences, which is already two orders past the
 * dozen or so write-combining buffers a core has. */
#define HBL_MAX_BURST_K  32
#define HBL_BURST_K_MAX  512

/* "1,2,4,8" -> ints.  Returns the count, or -1 on anything unparseable --
 * NOT a partial list: a k list that silently lost its tail would move the
 * knee, and the knee is the measurement. */
static int hbl_parse_int_list(const char *s, int *out, int max)
{
    if (!s || !*s) return -1;
    int n = 0;
    const char *q = s;
    while (*q) {
        while (*q == ',' || *q == ' ' || *q == '\t') q++;
        if (!*q) break;
        char *end = NULL;
        errno = 0;
        long v = strtol(q, &end, 10);
        if (errno || end == q) return -1;
        if (n >= max) return -1;
        out[n++] = (int)v;
        q = end;
        if (*q && *q != ',' && *q != ' ' && *q != '\t') return -1;
    }
    return n > 0 ? n : -1;
}

/* What the PROBE does per line, resolved from --pressure-dir in threads mode.
 * The rule in one sentence: probe loop == pressure loop + one fence + rdtscp
 * per line.  Same instructions, same operation; only the fence, the timing and
 * the address set differ, and all three are deliberate (ds §3.2). */
#define HBL_VOP_CHASE        0           /* --targets: the dependent chase    */
#define HBL_VOP_WB_OLD       1           /* --targets --victim-op write       */
/* Everything from here up is the THREAD LADDER's probe; `>= HBL_VOP_RD` is
 * the one test that selects it, so the three must stay the top three. */
#define HBL_VOP_RD           2           /* 2 x AVX2 load  + LFENCE           */
#define HBL_VOP_NT           3           /* 2 x stream store + MFENCE         */
#define HBL_VOP_WB           4           /* seed dirty, then CLFLUSH + MFENCE */
/* rsf_bwlat (ds 2026-09-05 s3.4.2): the RS write probe -- store; MFENCE;
 * CLFLUSH; MFENCE, three rdtscp, so the RFO half (where the home's RSF insert
 * happens) and the writeback half are both timed.  >= HBL_VOP_RD, so it rides
 * the thread ladder's probe path. */
#define HBL_VOP_WRRFO        5
/* --probe-kind: follow = the probe runs --pressure-dir's kernel (the self-load
 * rule, and every earlier run); rd_ls / wr_rs pin it regardless (ds s3.4.3). */
#define HBL_PK_FOLLOW        0
#define HBL_PK_RD_LS         1
#define HBL_PK_WR_RS         2
/* --pool-cha: where the pressure's addresses come from (ds s3.3).  none = the
 * contiguous stripes every earlier run had; same / diff = the lines of extra
 * 1 GiB windows whose HOME CHA is X / Y, walked in Gray-code order; spread =
 * the contiguous stripes again, labelled as the ds's hash-spread control. */
#define HBL_POOL_NONE        0
#define HBL_POOL_SAME        1
#define HBL_POOL_DIFF        2
#define HBL_POOL_SPREAD      3
#define HBL_POOL_MAX_WIN     16
/* The probe's histogram: 1 ns bins to 262 144 ns, plus one overflow bin.
 * EVERY sample enters it -- the throttle is gone in threads mode, so a 2 s
 * window holds millions of samples and an array of ticks cannot.  1 MiB of
 * counters, but the working part is the few bins around p50. */
#define HBL_HIST_BINS        262144
#define HBL_HIST_N           (HBL_HIST_BINS + 1)
/* The ORDERED artifact beside the histogram: every k-th sample, k chosen so
 * 65 536 points span the whole window.  A histogram cannot answer "where in
 * the window were the slow samples", which is the one question the burst
 * argument turns on. */
#define HBL_RAW_POINTS       65536
/* The CHA-X construction (ds §3.1, §5.2 G-cha 1).  HAMMER_K is cha_sieve's
 * loop length; PURITY_N lines are sampled out of the family and hammered. */
#define HBL_HAMMER_K         2000
#define HBL_HAMMER_TRIES     4
#define HBL_PURITY_N         64
/* How many sampled lines may come back "the hammer could not tell" before the
 * check stops being a check.  A line that localizes to the WRONG slice is
 * never tolerated -- see the G-cha 1 block for why the two are different. */
#define HBL_PURITY_UNRES_MAX 3
/* The probe's window is ONE 1 GiB hugepage and nothing smaller: the PA->CHA
 * table is only valid inside one such page (plat_addr_map.h), so a family
 * solved for a 2 MiB fallback would be addresses in the wrong window. */
#define HBL_WINDOW_BYTES     (1ULL << 30)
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
#define HBL_SHALLOW_HOP      0.30        /* solo cas/hop below this => L1 hit  */
/* --pressure-dir, resolved.  RD is the historical 8-chain AVX2 load kernel,
 * NT the 2026-09-02 full-line non-temporal store, WB the 2026-09-03 same-op
 * writeback kernel (seed dirty, then flush) -- see cfg.pressure_dir. */
#define HBL_PRESS_RD  0
#define HBL_PRESS_NT  1
#define HBL_PRESS_WB  2
#define HBL_PRESS_ST  3   /* plain cached stores, no flush: the RS keeps the line (ds 2026-09-05 rev 4) */
/* --flush-insn, resolved.  The WB kernel's flush step. */
#define HBL_FLUSH_CLFLUSH    0
#define HBL_FLUSH_CLFLUSHOPT 1
#define HBL_FLUSH_CLWB       2
/* --expect hit: the victim ring is meant to be cache-resident, so the DRAM
 * proofs above invert.  The gate is the victim's OWN retired-load level mix
 * (BW_VCORE_SET_LEVELS), never the socket-wide iMC counter: cas/hop counts
 * every tenant on the socket and reads ~1.3/hop on a co-tenanted box even
 * when the victim never leaves the LLC, so it cannot gate a hit run. */
#define HBL_HIT_MISS_HOP     0.20        /* L3 misses/hop above this => not a hit */
/* The floor exists only to keep the chase statistically meaningful, not to
 * name a cache level.  It was 64 KiB until 2026-08-20, which silently made an
 * L1-RESIDENT victim inexpressible on this machine: L1d is 48 KiB per core, so
 * the smallest ring the probe would accept already spilled into L2.  The
 * path1 figure set needs an L1 rung, so the floor is now 8 KiB = 1024 slots
 * = 128 lines, which is still 8x the chase depth of one --hops 512 sample. */
#define HBL_HIT_RING_MIN     (8ULL << 10)

/* Retired-load level mix of one victim pass, per hop. */
typedef struct {
    double l1, l2, l3, miss;
    int    ok;
} hbl_lvl_t;

#define HBL_CSV_HEADER \
    "schema_version,run_id,rep,target_bw_gib_s,achieved_bw_gib_s," \
    "achieved_bw_cov,pressure_socket,pressure_node,pressure_cpus," \
    "pressure_threads,pressure_ws_bytes,pressure_chunk_bytes," \
    "pressure_completed_bytes,victim_cpu,victim_socket,victim_node," \
    "victim_target,victim_ws_bytes,victim_ring_seed,victim_hops_per_sample," \
    "victim_samples,lat_p50_ns,lat_p95_ns,lat_p99_ns,lat_mean_ns," \
    "solo_before_p50_ns,solo_after_p50_ns,delta_p50_ns,overlap_frac," \
    "imc_cas_rd,imc_cas_wr,tor_inserts,tor_occupancy,llc_miss," \
    "upi_flits,hdm_beats,cha_group,cha_ev2,cha_ev3," \
    "rpq_inserts,rpq_occupancy,wpq_inserts,vcore_khz," \
    "vcore_clk,vcore_offc_occ,vcore_offc_ins,vcore_l1d_pend," \
    "valid,window_s,solo_cas_per_hop,notes,expect,solo_l3_miss_per_hop," \
    "interf_group,interf_target_gib_s,interf_achieved_gib_s,interf_skipped," \
    "co_l1_per_hop,co_l2_per_hop,co_l3_per_hop,co_miss_per_hop," \
    "tor_inserts_home,tor_occupancy_home,cha_ev2_home,cha_ev3_home," \
    "m2m_dir_lookup,m2m_dir_update,m2m_imc_rd,m2m_imc_wr,wpq_occupancy," \
    "pressure_dir,flush_insn,press_seed_lines," \
    /* ---- schema 9: the THREAD LADDER (ds 2026-09-03 host-selfload-threads
     * s7.2).  APPEND ONLY -- schema 8's columns are untouched and a
     * `--targets` row fills every one of these with its "not applicable"
     * value, so one reducer reads both modes.  target_bw_gib_s is -2 on a
     * threads row (-1 already means unpaced). */ \
    "ladder_mode,press_threads_active,press_cpus_active," \
    "probe_op,probe_fence,probe_frame_ns,probe_lines,probe_gib_s," \
    "achieved_total_gib_s,lat_p25_ns,lat_p75_ns,hist_samples," \
    "raw_decimate_k,probe_cha,probe_cha_home,family_m,family_lines," \
    "po_press_lines," \
    "x_s0_co,x_s1_co,x_s2_co,x_s3_co," \
    "x_s0_po,x_s1_po,x_s2_po,x_s3_po," \
    "ctl_mean_s0_co,ctl_mean_s1_co,ctl_mean_s2_co,ctl_mean_s3_co," \
    "ctl_sd_s0_co,ctl_sd_s1_co,ctl_sd_s2_co,ctl_sd_s3_co," \
    "ctl_mean_s0_po,ctl_mean_s1_po,ctl_mean_s2_po,ctl_mean_s3_po," \
    "xh_s0_co,xh_s1_co,xh_s2_co,xh_s3_co," \
    "xh_s0_po,xh_s1_po,xh_s2_po,xh_s3_po," \
    "ctlh_mean_s0_co,ctlh_mean_s1_co,ctlh_mean_s2_co,ctlh_mean_s3_co," \
    "own_s0,own_s1,own_s2,own_s3," \
    /* ---- schema 10: the QUEUE-CHAIN CENSUS (ds 2026-09-04 s7.2).
     * APPEND ONLY again.  A run that names none of the new flags fills every
     * column below with its "not applicable" value -- an empty cell for a
     * counter that was never opened, `dir` / `none` for the two set names,
     * -1 / 0 for the burst pair -- so schema 9's columns and a schema-9
     * argv's values are both unchanged.
     *
     * m2m_s0..s3 are the SELECTED set's four slots.  Under `dir` they are
     * the same four numbers as m2m_dir_lookup..m2m_imc_wr and BOTH are
     * written: the old columns are a data contract for runs already
     * published, and the new ones are how a reducer reads any set without
     * knowing which. */ \
    "m2m_set,m2m_s0,m2m_s1,m2m_s2,m2m_s3,m2m_mux_frac," \
    "upi_set,upi_r0,upi_r1,upi_r2,upi_r3," \
    "upi_h0,upi_h1,upi_h2,upi_h3,upi_mux_frac," \
    "vcore_set,press_set,press_ncpu," \
    "press_c0,press_c1,press_c2,press_c3," \
    "press_po_c0,press_po_c1,press_po_c2,press_po_c3," \
    "cms_tile_x_s0,cms_tile_x_s1,cms_tile_x_s2,cms_tile_x_s3," \
    "burst_k,burst_count," \
    /* ---- schema 11: rsf_bwlat (ds 2026-09-05 s7.2).  APPEND ONLY again.
     * mem_kind / home_socket / press_node / probe_node / probe_kind / cha_rel
     * say which memory, whose home, whose pressure and which arm; the t_rfo /
     * t_wb blocks are the wr_rs probe's two halves (empty on every other
     * kernel); sock0_s0..3 / sock1_s0..3 are the co_run window's PER-SOCKET
     * sums of the group's four slots, because the requester socket's IPQ is
     * a witness (ds s5.2 G-ipq) and no earlier column carried socket 0. */ \
    "mem_kind,home_socket,press_node,probe_node,probe_kind,cha_rel,cha_y," \
    "pool_windows,pool_cha_bytes,pool_lines," \
    "t_rfo_mean_ns,t_rfo_p25_ns,t_rfo_p50_ns,t_rfo_p75_ns," \
    "t_wb_mean_ns,t_wb_p25_ns,t_wb_p50_ns,t_wb_p75_ns," \
    "sock0_s0,sock0_s1,sock0_s2,sock0_s3,sock1_s0,sock1_s1,sock1_s2,sock1_s3," \
    /* ---- schema 12: ntw_nail (ds 2026-09-05 s7).  APPEND ONLY again.  The
     * peer toucher's identity and its line count / seconds in the two
     * windows it runs in; -1 / none / 0 when there is no peer. */ \
    "peer_cpu,peer_mode,peer_depth,peer_lines_po,peer_lines_co," \
    "peer_secs_po,peer_secs_co"

/* ------------------------------------------------------------------ */
/* Configuration                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    int         host_socket;
    int         host_node;         /* where the CPUs come from        */
    /* Where the MEMORY comes from. -1 = same as host_node, which is the
     * historical behaviour and the only one this probe had until 2026-08-17.
     * Splitting them is what makes the cross-socket row possible: CPUs on the
     * device socket, DRAM on the remote one. The victim ring and the pressure
     * buffer BOTH move — a run with the ring on one node and the pressure on
     * the other would measure two different paths at once. */
    int         mem_node;
    int         victim_cpu;        /* -1 = auto (first pair's cpu0)   */
    const char *pressure_cpus;     /* optional "a:b,c:d,..." override */
    const char *targets;           /* "0,25,...,unpaced"              */
    const char *chunk_bytes;
    const char *ws_per_core;
    /* --stripe-split (ds 2026-09-03 rev 2, s2 `stripe` / `pool`).  "fixed" =
     * one --ws-per-core stripe per worker, released or not (rev 1, and the
     * only shape --targets ever had).  "pool" = at every rung the WHOLE
     * pressure pool (--ws-per-core x 31) is re-split among the N released
     * workers, so the rung's footprint is the pool whatever N is. */
    const char *stripe_split;
    const char *ring_bytes;
    int         hops;
    int         samples;
    int         reps;
    double      window_s;
    double      warmup_s;
    long long   ring_seed_cli;    /* CLI dst (PLAT_OPT_U64 is long long)     */
    int         pin_uncore;
    const char *imc_witness;       /* "auto" | "off"                  */
    /* CHA counter group for the co-window bracket.  "occ" (default) is the
     * historical all-IA TOR residency pair; "tor_drd" swaps in the
     * demand-data-read-miss pair (the victim's class); "ingress" swaps in
     * the pre-TOR RxC.IRQ pair.  One group per run — the three occupancy
     * events are all ctr0-only, so a decomposition takes three runs. */
    const char *cha_group;
    /* "off" (default) disables the four classic HW prefetchers plus the L2
     * AMP (MSR 0x1a4 |= 0x2f) on every physical core this run uses, and
     * restores them at exit.  "on" leaves the MSR as found.
     *
     * The default is OFF because the pressure walk is a SEQUENTIAL stream:
     * with the prefetchers on, the unpaced ceiling is partly the prefetcher's
     * number, not the core's, and the two are not separable after the fact.
     * Every host bandwidth run in this repo before 2026-08-18 was taken with
     * them ON and did not record the MSR -- see msr_1a4_before_run below,
     * which is why those runs cannot be compared against these. */
    const char *prefetch;

    /* E8 (work order 2026-09-02): what the PRESSURE does and what the VICTIM
     * does, independently.  Both default to the historical read, so every
     * earlier run reproduces.  A write victim under a read pressure would put
     * a writeback on a read x axis, which is the confound dram_rw_bwlat's
     * ds §5.4 names -- so the two are separate axes here too, and the
     * manifest records both. */
    const char *pressure_dir;      /* "rd" (default) | "wr" | "wb" */
    const char *victim_op;         /* "read" (default) | "write" */

    /* SELF-LOAD MEANS THE PRESSURE IS THE PROBE'S OWN OPERATION
     * (ds doc/specs/2026-09-03-wr-selfload-sameop-ds.zh.md section 0).
     * `wr` is the 2026-09-02 NT-store pressure: one media write per line and
     * nothing else, which keeps the x axis pure but makes the pressure a
     * DIFFERENT opcode from the write probe (an NT store never enters the
     * CLFlush TOR class the probe's CLFLUSH inserts into).  `wb` is the
     * same-op kernel: seed a sub-batch of lines dirty with ordinary stores,
     * MFENCE, then flush them back -- byte for byte what hbl_victim_fn does
     * on its one timed line.  The seed's RFO read is deliberately untimed and
     * deliberately present; the x axis is the FLUSH byte rate and the equal
     * volume of RFO reads on the media is a documented blind spot, not a
     * defect (ds section 10 blind spot 1). */
    const char *flush_insn;        /* "clflush" (default) | "clflushopt" | "clwb" */

    /* Where the phase-0 ceiling this run's rungs were spaced on came from.
     * Free text (a run directory), recorded verbatim in the manifest; a
     * ladder whose rungs cannot be traced to the measurement that set them
     * is not reproducible (ds section 7.4). */
    const char *ceiling_source;

    /* dram = the victim ring is bigger than the LLC and every hop reaches
     * memory (path2, the original and default behaviour).  hit = the ring is
     * cache-resident and the run measures loaded CACHE-hit latency (path1). */
    const char *expect;

    /* The third-party interferer (path1 Phase 4).  Off by default, and
     * --interf-group none reproduces every earlier run exactly. */
    const char *interf_group_s;
    const char *interf_cpus_s;
    double      interf_target;
    int         interf_chunk_lines;
    int         interf_threads;
    const char *interf_bytes_s;
    const char *hit_vcore;

    /* --pin-freq: hold scaling_min = scaling_max = cpuinfo_max_freq on every
     * cpu this run uses, so the governor cannot downclock the victim core
     * mid-run.  DEFAULT ON since 2026-08-20, and the reason is a measured
     * corruption, not a precaution.
     *
     * plat_cpu_pin_and_ramp() ramps a thread with a busy loop and deliberately
     * does NOT touch cpufreq sysfs (plat_cpu.h), so `schedutil` stays free to
     * drop the core afterwards -- and on this box it does.  A dependent-load
     * chase is core-clock-bound at the private levels, so the whole curve then
     * moves by exactly the clock ratio with every cache counter unchanged:
     * interC_L2_none read 3.9 ns in repetition 1 and 7.9 ns in 2 and 3, with
     * l2 = 0.951 hits per hop in all three -- the same 15.6 cycles at half the
     * frequency.  Re-running it reproduced the same shape, so it is systematic
     * rather than bad luck.  NOTHING inside this probe caught it: the validity
     * gate asks where the load was served and that answer was right every
     * time.
     *
     * Runs before 2026-08-20 did not pin and are therefore NOT comparable to
     * pinned ones at the private levels; compare `pin_freq` in the manifest
     * before putting two runs on one axes. */
    int         pin_freq;

    /* ---- the THREAD LADDER's own options (ds 2026-09-03) --------------- */
    /* "0,1,2,...": the ladder is a list of PRESSURE THREAD COUNTS, and the
     * bandwidth of a rung is whatever N threads deliver flat out.  Mutually
     * exclusive with --targets: a run either paces or counts threads, and a
     * row that carried both would not say which produced its x. */
    const char *threads;
    /* "auto" = the CHA the window's first line hammers to; a number solves
     * for that slice instead.  P2 and P4 need not pick the same X and the
     * manifest records both (ds s11 item 8). */
    const char *probe_cha_s;
    /* The measured PA->CHA table.  REQUIRED in threads mode: the family is a
     * coset of its kernel, and there is no fallback that could be right. */
    const char *map_in;
    /* The phase-0 top-rung bandwidth, GiB/s.  0 = the gate is unarmed. */
    double      ceiling_gib_s;
    /* Which core's requests the FILTER0 tid selects, for the tor_own /
     * irq_own groups.  Resolved from --victim-cpu; the option only exists so
     * a run can say "no tid" explicitly. */
    int         cha_tid_probe;

    /* resolved */
    int      press_wr, vic_wr;
    int      stripe_pool;         /* 1 = --stripe-split pool                 */
    int      ladder_mode;         /* HBL_LADDER_*                            */
    int      rung_list[HBL_MAX_RUNGS];
    int      nrungs;
    int      probe_cha_req;       /* -1 = auto                               */
    int      vop;                 /* HBL_VOP_*                               */
    int      press_kind;          /* HBL_PRESS_*                             */
    int      flush_kind;          /* HBL_FLUSH_*                             */
    int      expect_hit;
    /* 1 when the victim-core counters are programmed with
     * BW_VCORE_SET_LEVELS (the retired-load level mix) rather than the
     * offcore pair.  Two callers ask for it: --expect hit, and the thread
     * ladder's `rd` kernel -- whose G-shallow gate is a PER-THREAD L3 miss
     * count, because the iMC's CAS counter is socket-wide and a loaded window
     * has 31 other cores in it (ds 2026-09-03 s5.2). */
    int      vcore_levels;
    hi_group_t interf_group;
    int      icpu[HBL_MAX_PAIRS];
    int      nicpu;
    uint64_t interf_bytes;
    uint64_t chunk, ws_per_core_b, ring_b;
    uint64_t ring_seed;
    double   target_list[HBL_MAX_TARGETS];
    int      ntargets;
    int      cha_gid;             /* resolved bw_pmon_group_t                */

    /* ---- the QUEUE-CHAIN CENSUS's options (ds 2026-09-04) -------------- */
    /* Which four M2M events this run programs.  DEFAULT `dir`, which is the
     * fixed table every earlier run used, so an argv that names none of the
     * options below reproduces schema 9 byte for byte. */
    const char *m2m_set;
    int         m2m_sid;          /* index into HBL_M2M_SETS               */
    /* Which M3UPI / UPI events, or `none`.  P4 ONLY: on a same-socket row
     * there is no link to time and the handles would read another row's
     * traffic. */
    const char *upi_set;
    int         upi_sid;          /* index into HBL_UPI_SETS, -1 = none    */
    /* ---- the PEER TOUCHER (ntw_nail ds 2026-09-05 s2 / s3) -------------
     * A thread on the OTHER socket that re-touches the probe's family
     * during the press_only + co_run windows: `hold` keeps a copy there,
     * `stale` reads and CLFLUSHOPTs so the home's directory says A with no
     * copy behind it.  delta_p50 (co_run - solo) is its effect on the probe. */
    int         peer_cpu;         /* -1 = no peer                          */
    const char *peer_mode_s;      /* "none" | "hold" | "stale"             */
    int         peer_mode;        /* HBL_PEER_*                            */
    int         peer_depth;       /* lines in flight per batch             */
    int         family_m;         /* 0 = the whole family; else clamp fam.m
                                   * to this (ntw_nail D/E: 13 = 512 KiB, so
                                   * a peer's copy stays in its L2)        */
    /* The probe core's event set, by name.  Empty = keep the inference the
     * probe has always made from the kernel and --expect. */
    const char *vcore_set;
    /* The PRESSURE cores' event set, or `none` (the default, and the
     * behaviour every earlier run had). */
    const char *press_set;
    int         press_sid;        /* BW_VCORE_SET_*, -1 = none             */
    /* The runner's names for this run's rungs ("parked,bottom,..."), recorded
     * verbatim in the manifest as `chain_points`.  The probe does nothing
     * else with it: the rungs themselves come from --threads. */
    const char *point_names;
    /* --probe-op-burst: the WC-buffer recycling probe (ds s3 item 4).  The
     * probe stops fencing every line and issues k distinct lines back to
     * back. */
    int         probe_burst;
    const char *burst_k_s;        /* "1,2,4,..." -- required with the above */
    int         burst_k[HBL_MAX_BURST_K];
    int         nburst_k;

    /* ---- rsf_bwlat (ds 2026-09-05) ----------------------------------------
     * Every default below is the behaviour the probe already had. */
    const char *mem_kind;         /* "dram" (default) | "hdm"                 */
    int         mem_hdm;
    const char *bdf;              /* the CXL device, for the home lookup      */
    int         home_socket;      /* resolved: mem_node, or the device's socket*/
    int         press_node;       /* -1 = --host-node                         */
    const char *probe_kind_s;     /* "follow" | "rd_ls" | "wr_rs"             */
    int         probe_kind;       /* HBL_PK_*                                 */
    const char *pool_cha_s;       /* "none" | "same" | "diff" | "spread"      */
    int         pool_cha;         /* HBL_POOL_*                               */
    const char *diff_cha_s;       /* "auto" | N                               */
    int         diff_cha_req;     /* -1 = auto                                */
    int         pool_windows;     /* 1 GiB windows the pool is built from     */
} cfg_t;

/* ---- the M2M event sets (ds 2026-09-04 s5.1 rows 9-12, and the -- table) --
 *
 * ENCODING PROVENANCE, and it is not the same for every row.  The uncore
 * guide's M2M section (pp.209-274) documents the DIRECTORY and IMC_* events
 * and does NOT document the tracker, write-tracker or WPQ-credit events at
 * all.  Those four sets are taken from the kernel's SPR JSON as printed by
 * `perf list --details` on THIS host, quoted verbatim beside each line and
 * re-checked before the first run (ds part 2 Task 8 step 1).  So the identity
 * gate JUDGES them rather than merely recording them: "perf says this event
 * exists" is not "this event counts what its name says".
 *
 * Every set is exactly four events, because a second handle on one PMU is
 * six events on four counters and the kernel then rotates -- the 2026-09-02
 * iMC bug (plat_pmon_imc.h's counter-budget note). */
typedef struct { const char *name; plat_imc_evt_t ev[4]; } hbl_m2m_set_t;
static const hbl_m2m_set_t HBL_M2M_SETS[] = {
    /* The fixed table every run before 2026-09-04 used.  Kept FIRST and kept
     * the default so an argv with no --m2m-set is unchanged.  Encodings:
     * guide Tables 2-259 (DIRECTORY_LOOKUP, 0x20, ANY = 0x01) and 2-261
     * (DIRECTORY_UPDATE, 0x21, umask[15:8] = the seven transition bits,
     * xtra[57:32] bit0 HIT | bit1 MISS -- "every update" is 0x037f combined). */
    { "dir", { { "DIRECTORY_LOOKUP.ANY", 0x20, 0x0001u },
               { "DIRECTORY_UPDATE.ANY", 0x21, 0x037fu },
               { "IMC_READS.ALL",  PLAT_M2M_EV_IMC_READS,  PLAT_M2M_UM_IMC_READS_ALL  },
               { "IMC_WRITES.ALL", PLAT_M2M_EV_IMC_WRITES, PLAT_M2M_UM_IMC_WRITES_ALL } } },
    /* Every request the M2M sends on to the iMC, both channels.  The pair
     * that says how long a request sat in the M2M after the CHA closed its
     * TOR entry -- the "after TOR" half of hypothesis A. */
    { "tracker", { { "TRACKER_OCCUPANCY.CH0", 0x33, 0x0001u },  /* uncore_m2m/event=0x33,umask=0x1/   */
                   { "TRACKER_INSERTS.CH0",   0x32, 0x0104u },  /* uncore_m2m/event=0x32,umask=0x104/ */
                   { "TRACKER_OCCUPANCY.CH1", 0x33, 0x0002u },  /* uncore_m2m/event=0x33,umask=0x2/   */
                   { "TRACKER_INSERTS.CH1",   0x32, 0x0204u } } }, /* event=0x32,umask=0x204/          */
    /* The write tracker, POSTED half.  Whether an NT write is posted or
     * non-posted here is a MEASUREMENT, not an assumption (ds s6 item 5): if
     * it comes back non-posted, the M2M owes the CHA a completion and that is
     * hypothesis A's mechanism, directly. */
    { "wr_posted", { { "WR_TRACKER_POSTED_OCCUPANCY.CH0", 0x47, 0x0001u },  /* event=0x47,umask=0x1 */
                     { "WR_TRACKER_POSTED_INSERTS.CH0",   0x48, 0x0001u },  /* event=0x48,umask=0x1 */
                     { "WR_TRACKER_POSTED_OCCUPANCY.CH1", 0x47, 0x0002u },  /* event=0x47,umask=0x2 */
                     { "WR_TRACKER_POSTED_INSERTS.CH1",   0x48, 0x0002u } } }, /* event=0x48,umask=0x2 */
    { "wr_nonposted", { { "WR_TRACKER_NONPOSTED_OCCUPANCY.CH0", 0x4c, 0x0001u },  /* event=0x4c,umask=0x1 */
                        { "WR_TRACKER_NONPOSTED_INSERTS.CH0",   0x4d, 0x0001u },  /* event=0x4d,umask=0x1 */
                        { "WR_TRACKER_NONPOSTED_OCCUPANCY.CH1", 0x4c, 0x0002u },  /* event=0x4c,umask=0x2 */
                        { "WR_TRACKER_NONPOSTED_INSERTS.CH1",   0x4d, 0x0002u } } }, /* event=0x4d,umask=0x2 */
    /* The M2M's own ingress from the mesh, plus the only WPQ-credit signal
     * this box has.  WPQ_NO_REG_CRD is a CYCLE count, not a queue: it is
     * divided by the same window's clock, never by an insert count. */
    { "rxc_wpqcrd", { { "RxC_AD_OCCUPANCY",    0x03, 0x0000u },  /* uncore_m2m/event=0x3/           */
                      { "RxC_AD_INSERTS",      0x02, 0x0001u },  /* uncore_m2m/event=0x2,umask=0x1/ */
                      { "WPQ_NO_REG_CRD.CHN0", 0x37, 0x0001u },  /* event=0x37,umask=0x1            */
                      { "WPQ_NO_REG_CRD.CHN1", 0x37, 0x0002u } } }, /* event=0x37,umask=0x2          */
};
#define HBL_NM2M_SETS ((int)(sizeof HBL_M2M_SETS / sizeof HBL_M2M_SETS[0]))

/* ---- the M3UPI / UPI event sets (ds 2026-09-04 s5.1 rows U1-U6) ----------
 *
 * TWO HANDLES PER SET, one on each socket, because a cross-socket segment has
 * two ends and they are different boxes: the requester's M3UPI queues the
 * request outbound, the home's returns the completion.  A set may leave
 * either end empty.  Both handles are on the SAME PMU -- one handle per PMU
 * per socket is the rule (ds s9 item 12) and two sockets are two PMU
 * instances, not two handles on one.
 *
 * The encodings and their traps are documented once, in plat_pmon_imc.h's
 * M3UPI block: the flow-queue occupancies are counter-0 only, CMS and
 * non-CMS events cannot share an M3UPI instance, and the BL flow queue's
 * CLASS NAMES ARE NOT TRUSTWORTHY -- Table 2-407 (inserts) and 2-408
 * (occupancy) give one name different bits, and perf transcribes 2-407
 * verbatim, so `perf list` resolves nothing.
 *
 * THE DEVIATION FROM ds s5.1's TABLE, and why.  The ds programs one bit per
 * BL set, taking each event's name from its own table, and says the identity
 * gate decides which class carries the write.  It cannot: identity judges the
 * INSERTS side only, so a set whose occupancy and inserts select different
 * classes divides one class by another and reports it in nanoseconds, with no
 * gate able to see it.  The BL sets therefore carry ONE occupancy (the
 * counter-0 restriction allows no more) and THREE inserts bits, so the run
 * measures which bit carries the traffic instead of assuming it.  Nothing is
 * re-encoded to fit -- every bit below is a bit the manual defines. */
typedef struct {
    const char *name;
    const char *pmu;                  /* "uncore_m3upi" | "uncore_upi"      */
    plat_imc_evt_t req[4];  int nreq; /* requester-socket handle            */
    plat_imc_evt_t home[4]; int nhome;/* home-socket handle (0 = none)      */
} hbl_upi_set_t;
static const hbl_upi_set_t HBL_UPI_SETS[] = {
    /* U1 -- the requester M3UPI's ingress from its own mesh: where a request
     * that is about to cross waits.  AD_REQ and BL_WB are read together
     * because WHICH of them carries an NT write is the measurement (ds s6
     * item 8): one WB with data, or a request plus a separate data beat. */
    { "m3_rxc", "uncore_m3upi",
      { { "RxC_OCCUPANCY_VN0.AD_REQ", PLAT_M3UPI_EV_RXC_OCCUPANCY_VN0, PLAT_M3UPI_UM_RXC_AD_REQ },
        { "RxC_INSERTS_VN0.AD_REQ",   PLAT_M3UPI_EV_RXC_INSERTS_VN0,   PLAT_M3UPI_UM_RXC_AD_REQ },
        { "RxC_OCCUPANCY_VN0.BL_WB",  PLAT_M3UPI_EV_RXC_OCCUPANCY_VN0, PLAT_M3UPI_UM_RXC_BL_WB  },
        { "RxC_INSERTS_VN0.BL_WB",    PLAT_M3UPI_EV_RXC_INSERTS_VN0,   PLAT_M3UPI_UM_RXC_BL_WB  } }, 4,
      { { NULL, 0, 0 } }, 0 },
    /* U2 -- the AD flow queue on both ends: the request going out on the
     * requester, the completion coming back on the home.  One flow-queue
     * occupancy per handle, which is the counter-0 restriction. */
    { "m3_flq_ad", "uncore_m3upi",
      { { "TxC_AD_FLQ_OCCUPANCY.VN0_REQ", PLAT_M3UPI_EV_TXC_AD_FLQ_OCC, PLAT_M3UPI_UM_AD_FLQ_VN0_REQ },
        { "TxC_AD_FLQ_INSERTS.VN0_REQ",   PLAT_M3UPI_EV_TXC_AD_FLQ_INS, PLAT_M3UPI_UM_AD_FLQ_VN0_REQ } }, 2,
      { { "TxC_AD_FLQ_OCCUPANCY.VN0_RSP", PLAT_M3UPI_EV_TXC_AD_FLQ_OCC, PLAT_M3UPI_UM_AD_FLQ_VN0_RSP },
        { "TxC_AD_FLQ_INSERTS.VN0_RSP",   PLAT_M3UPI_EV_TXC_AD_FLQ_INS, PLAT_M3UPI_UM_AD_FLQ_VN0_RSP } }, 2 },
    /* U3 -- the BL flow queue with the occupancy on BIT 1.  Both BL tables'
     * Description columns, and Table 2-405's whole layout, call bit 1 WB;
     * Table 2-407's Extension column alone calls bit 2 WB.  The three inserts
     * bits beside it are what settle which one the write actually uses -- see
     * the block comment above. */
    { "m3_flq_bl_wb", "uncore_m3upi",
      { { "TxC_BL_FLQ_OCCUPANCY.VN0_B1", PLAT_M3UPI_EV_TXC_BL_FLQ_OCC, PLAT_M3UPI_UM_BL_FLQ_VN0_B1 },
        { "TxC_BL_FLQ_INSERTS.VN0_B0",   PLAT_M3UPI_EV_TXC_BL_FLQ_INS, PLAT_M3UPI_UM_BL_FLQ_VN0_B0 },
        { "TxC_BL_FLQ_INSERTS.VN0_B1",   PLAT_M3UPI_EV_TXC_BL_FLQ_INS, PLAT_M3UPI_UM_BL_FLQ_VN0_B1 },
        { "TxC_BL_FLQ_INSERTS.VN0_B2",   PLAT_M3UPI_EV_TXC_BL_FLQ_INS, PLAT_M3UPI_UM_BL_FLQ_VN0_B2 } }, 4,
      { { NULL, 0, 0 } }, 0 },
    /* U4 -- the same queue with the occupancy on BIT 2, the other candidate.
     * Running both makes the pairing decidable: for each occupancy bit the
     * run has all three inserts bits, so the reducer can pair the occupancy
     * with the inserts bit that reads one per line and say which it was. */
    { "m3_flq_bl_ncb", "uncore_m3upi",
      { { "TxC_BL_FLQ_OCCUPANCY.VN0_B2", PLAT_M3UPI_EV_TXC_BL_FLQ_OCC, PLAT_M3UPI_UM_BL_FLQ_VN0_B2 },
        { "TxC_BL_FLQ_INSERTS.VN0_B0",   PLAT_M3UPI_EV_TXC_BL_FLQ_INS, PLAT_M3UPI_UM_BL_FLQ_VN0_B0 },
        { "TxC_BL_FLQ_INSERTS.VN0_B1",   PLAT_M3UPI_EV_TXC_BL_FLQ_INS, PLAT_M3UPI_UM_BL_FLQ_VN0_B1 },
        { "TxC_BL_FLQ_INSERTS.VN0_B2",   PLAT_M3UPI_EV_TXC_BL_FLQ_INS, PLAT_M3UPI_UM_BL_FLQ_VN0_B2 } }, 4,
      { { NULL, 0, 0 } }, 0 },
    /* U5 -- the link layer itself, Tx on the requester and Rx on the home.
     * CLOCKTICKS rides in BOTH handles because the UPI box counts kfclks and
     * not uncore clocks, so the ns conversion needs the link's own clock from
     * the SAME window (ds s10 item 7).  TxL_INSERTS / TxL_OCCUPANCY take no
     * unit mask -- there is no such table in the guide.
     * A NEAR-ZERO RESIDENCY HERE IS THE HEALTHY READING: the guide says the
     * TxQ is bypassed except under L0p and link-layer retry (p208). */
    { "upi_ll", "uncore_upi",
      { { "TxL_OCCUPANCY", PLAT_UPI_EV_TXL_BUF_OCC,     0x00u },
        { "TxL_INSERTS",   PLAT_UPI_EV_TXL_BUF_INSERTS, 0x00u },
        { "CLOCKTICKS",    PLAT_UPI_EV_CLOCKTICKS,      0x00u } }, 3,
      { { "RxL_OCCUPANCY.ALL", PLAT_UPI_EV_RXL_BUF_OCC,     PLAT_UPI_UM_SLOTS },
        { "RxL_INSERTS.ALL",   PLAT_UPI_EV_RXL_BUF_INSERTS, PLAT_UPI_UM_SLOTS },
        { "CLOCKTICKS",        PLAT_UPI_EV_CLOCKTICKS,      0x00u } }, 3 },
    /* U6 -- the home M3UPI's egress onto the home mesh, i.e. the last hop
     * before the home CHA.  These are the SHARED MESH-STOP events (guide p38
     * lists CHA, M2PCIe and M3UPI as the boxes that carry them), so this set
     * programs NOTHING ELSE: CMS and non-CMS events cannot share an M3UPI
     * instance (p292).  The runner must never pair it with another M3UPI set
     * in one run.  Whether perf accepts these raw codes on uncore_m3upi is
     * checked live before the campaign; if it does not, the set is dropped. */
    { "m3_cms_home", "uncore_m3upi",
      { { NULL, 0, 0 } }, 0,
      /* ONE OCCUPANCY, like every CMS group in bw_pmon.c.  The CMS counter
       * restriction is UNDOCUMENTED (plat_msr.h), and this repo's rule is one
       * occupancy per program because a second one has already produced a
       * silent zero here once -- the TORQ withdrawal.  So the BL pair is the
       * residency (BL is where a write's data travels, which is the segment
       * the chain needs) and AD contributes its INSERTS as a volume figure
       * beside it.  CYCLES_FULL fills the fourth slot: it is a cycle count,
       * not a queue, so it cannot be mistaken for a second residency. */
      { { "TxR_HORZ_OCCUPANCY.BL_ALL",   CMS_EV_TxR_HORZ_OCCUPANCY,   UM_CMS_BL_ALL },
        { "TxR_HORZ_INSERTS.BL_ALL",     CMS_EV_TxR_HORZ_INSERTS,     UM_CMS_BL_ALL },
        { "TxR_HORZ_INSERTS.AD_ALL",     CMS_EV_TxR_HORZ_INSERTS,     UM_CMS_AD_ALL },
        { "TxR_HORZ_CYCLES_FULL.BL_ALL", CMS_EV_TxR_HORZ_CYCLES_FULL, UM_CMS_BL_ALL } }, 4 },
    /* U7 -- ntw_nail (ds 2026-09-05 s5): flit COUNTS, see the note after
     * HBL_NUPI_SETS.  Encodings from plat_pmon_imc.h (Tables 2-224 / 2-230,
     * verified 2026-08-28) and `perf list --details` on this host
     * (unc_upi_txl_flits.all_data = event 0x2 umask 0xf, .non_data = 0x97). */
    { "upi_flits", "uncore_upi",
      { { "TxL_FLITS.ALL_DATA", PLAT_UPI_EV_TXL_FLITS, PLAT_UPI_UM_FLITS_ALL_DATA },
        { "TxL_FLITS.NON_DATA", PLAT_UPI_EV_TXL_FLITS, PLAT_UPI_UM_FLITS_NON_DATA },
        { "CLOCKTICKS",         PLAT_UPI_EV_CLOCKTICKS, 0x00u } }, 3,
      { { "RxL_FLITS.ALL_DATA", PLAT_UPI_EV_RXL_FLITS, PLAT_UPI_UM_FLITS_ALL_DATA },
        { "RxL_FLITS.NON_DATA", PLAT_UPI_EV_RXL_FLITS, PLAT_UPI_UM_FLITS_NON_DATA },
        { "CLOCKTICKS",         PLAT_UPI_EV_CLOCKTICKS, 0x00u } }, 3 },
};
#define HBL_NUPI_SETS ((int)(sizeof HBL_UPI_SETS / sizeof HBL_UPI_SETS[0]))
/* U7 (ntw_nail ds 2026-09-05 s5, "upi_flits") lives in the table above,
 * appended last: the link layer's FLIT COUNTS, Tx on the requester and Rx on
 * the home, data and non-data apart.  Per op these count the messages a
 * request exchanges across the link -- a read sends one request-class flit
 * and gets four data flits back; a write's non-data count minus the CLFLUSH
 * write-back's is the number of extra exchanges the NT store makes.  No
 * occupancy, no residency, no G-clk gate (that gate is keyed on "upi_ll"). */

/* How many events this run's --upi-set programs at each end.  0 when the run
 * named no set at all, which makes every upi_* column empty. */
static int upis_nreq(const cfg_t *c)
{
    return c->upi_sid >= 0 ? HBL_UPI_SETS[c->upi_sid].nreq : 0;
}
static int upis_nhome(const cfg_t *c)
{
    return c->upi_sid >= 0 ? HBL_UPI_SETS[c->upi_sid].nhome : 0;
}

/* The name the CSV's `vcore_set` column carries -- the DISPATCH KEY for the
 * four vcore_* columns, whose names are the offcore set's under every set.
 * One function so the manifest and the row can never disagree. */
static const char *vcore_set_name(const cfg_t *c)
{
    if (c->vcore_set[0]) return c->vcore_set;
    if (c->expect_hit)   return c->hit_vcore;
    return c->vcore_levels ? "levels" : "offcore";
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

/* "0,25,50,unpaced,100" -> doubles; "unpaced" -> -1 (full throttle). */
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

/* The socket a PCIe device hangs off, from sysfs.  -1 when unreadable.  The
 * HDM node has no cores, so its home cannot be read off the node the way the
 * two DRAM nodes' can (ds 2026-09-05 s3.2). */
static int hbl_pci_numa_node(const char *bdf)
{
    char path[160];
    int  v = -1;
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/numa_node", bdf);
    if (read_sysfs_first_int(path, &v) != 0) return -1;
    return v;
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
 * that is not exactly 2 online siblings per core. */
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

/* path1's interference vocabulary.
 *
 * `behind` is deliberately absent.  In path2 the victim walks its extent once
 * and never returns, so touching a line it has already passed is a position-
 * only conflict -- structure without coherence.  A path1 victim LOOPS a small
 * resident set, so every line it holds is one it will read again within a lap:
 * there is no same-region structure-only construction to build, and what
 * would remain (a conflict set that evicts by capacity) is `unrel` with a
 * different arena size.
 *
 * `ring_*` is the coherence-conflict group, and it reuses the inwin
 * machinery rather than adding a new one: with the victim cursor pinned at 0
 * and the window opened to the whole extent, hi_window_pick_inwin() draws
 * uniformly from the victim's entire resident ring.  That is exactly path1's
 * conflict -- the victim has no cursor to be inside of. */
/* Async-signal-safe: plat_cpu_freq_restore_all() is plain pwrite on fds the
 * pin already opened, and _exit() skips the atexit chain the default handler
 * would never have reached anyway. */
/* Defined below, beside pin_uncore(); declared here because the signal handler
 * is installed before it. */
static void unpin_uncore_sig(void);

static void hbl_freq_restore_sig(int sig)
{
    /* THIS HANDLER OVERRIDES exp_init's, so it owns BOTH obligations.
     * plat_cpu_prefetch_off() registers its restore on atexit AND on
     * SIGINT/SIGTERM; installing this handler afterwards replaces that
     * second half, and _exit() below skips the first -- so a Ctrl-C left
     * MSR 0x1a4 = 0x2f on 32 cores and the NEXT experiment on this box ran
     * unprefetched without knowing it.  Both restores are
     * async-signal-safe (bare pwrites on fds that stay open). */
    plat_cpu_prefetch_restore_all();
    plat_cpu_freq_restore_all();
    unpin_uncore_sig();
    _exit(128 + sig);
}

/* @is_ring says the group aims at the victim's own ring; @is_parked says the
 * pool is started but never released.
 *
 * WHY `parked` IS A GROUP AND NOT `--interf-target 0`. Eight spinning threads
 * move the package off its single-core turbo point: at L1 the same victim
 * reads 1.3 ns with no pool and 1.5 ns with a parked one, and that 15 % is
 * the clock, not interference. A by-level figure whose three colours sit on
 * two different clock points is comparing the wrong thing. But writing it as
 * `--interf-group unrel_rd --interf-target 0` would put a no-interference
 * cell on disk under an `unrel_rd` label, which is the trap the target-0
 * refusal below exists to stop. A name of its own gives the honest CSV row
 * AND keeps the refusal. */
static hi_group_t parse_interf_group(const char *s, int *is_ring, int *is_parked)
{
    *is_ring = 0;
    *is_parked = 0;
    if (!strcmp(s, "none"))     return HI_G_NONE;
    if (!strcmp(s, "parked"))   { *is_parked = 1; return HI_G_UNREL_RD; }
    if (!strcmp(s, "unrel_rd")) return HI_G_UNREL_RD;
    if (!strcmp(s, "unrel_wr")) return HI_G_UNREL_WR;
    if (!strcmp(s, "ring_rd"))  { *is_ring = 1; return HI_G_INWIN_RD; }
    if (!strcmp(s, "ring_wr"))  { *is_ring = 1; return HI_G_INWIN_WR; }
    return (hi_group_t)-1;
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
/* THE PIN'S FDS ARE KEPT OPEN so the signal handler can undo it.  A Ctrl-C
 * used to leave MSR 0x620 at 0x1717 on both sockets: the handler _exit()s,
 * which skips the `out:` label's pin_uncore(0), and the uncore then stayed at
 * a fixed 2.3 GHz for every later user of the machine -- silently, because a
 * pinned uncore does not look broken, it looks quiet.  Observed 2026-09-03
 * after interrupting a campaign.  With the fds already open the restore is a
 * bare pwrite, which is async-signal-safe. */
static int g_uncore_fd0 = -1, g_uncore_fd32 = -1;

static int pin_uncore(int on)
{
    if (g_uncore_fd0 < 0 && open_msr_fd(&g_uncore_fd0, 0) != 0) {
        perror("open_msr_fd(0)"); return -1;
    }
    if (g_uncore_fd32 < 0 && open_msr_fd(&g_uncore_fd32, 32) != 0) {
        perror("open_msr_fd(32)"); return -1;
    }
    uint64_t v = on ? 0x1717ULL : 0x817ULL;
    int rc = 0;
    if (write_msr(g_uncore_fd0, 0x620, v) != 0)  rc = -1;
    if (write_msr(g_uncore_fd32, 0x620, v) != 0) rc = -1;
    printf("[uncore] %s %s\n", on ? "pinned" : "restored",
           rc ? "(write failed)" : "0x620");
    return rc;
}

/* The same restore with no printf and no allocation, for the signal path. */
static void unpin_uncore_sig(void)
{
    const uint64_t v = 0x817ULL;
    if (g_uncore_fd0  >= 0) (void)write_msr(g_uncore_fd0,  0x620, v);
    if (g_uncore_fd32 >= 0) (void)write_msr(g_uncore_fd32, 0x620, v);
}

/* Unfreeze the global PMON freeze bit on both sockets (MSR 0x2ff0).  The CHA
 * sampler freezes on stop, and a frozen bit makes every later perf read 0. */
static void unfreeze_pmon(void)
{
    int fd0, fd32;
    if (open_msr_fd(&fd0, 0) == 0) { pmon_freeze_all(fd0, 0); close(fd0); }
    if (open_msr_fd(&fd32, 32) == 0) { pmon_freeze_all(fd32, 0); close(fd32); }
}

/* Ensure node @node has >= @need_bytes of 2 MiB hugepages free. */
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
    /* HBL_PRESS_RD = the historical 8-chain AVX2 load kernel.
     *
     * HBL_PRESS_NT = a full-line non-temporal store kernel, added 2026-09-02
     * for E8: the queue-bar figure's WRITE bars need this path loaded by
     * WRITES, and a read pressure would put a write probe on a read x axis.
     * NT and not an ordinary store because NT is ONE memory operation per
     * line (cas_wr/op = 1.00, cas_rd/op ~ 0.01, measured in wr_saturation),
     * so the achieved GB/s IS the memory traffic.
     *
     * HBL_PRESS_WB = the SAME-OP kernel (ds 2026-09-03).  NT bought a clean
     * x axis at the price of a different opcode from the probe, and a queue
     * bar whose counter segments describe an NT store while its probe marker
     * describes a CLFLUSH cannot say where one write waits.  This kernel
     * pays the RFO read back to get the opcode identity: seed a sub-batch
     * dirty with ordinary stores, MFENCE, flush the sub-batch, MFENCE.  The
     * achieved byte rate counts the FLUSHED lines only; the equal volume of
     * RFO reads is on the media and is a stated blind spot. */
    int                kind;
    int                flush_kind;    /* HBL_FLUSH_*, WB kernel only         */
    const char        *stripe;        /* this worker's stripe base           */
    uint64_t           stripe_bytes;
    uint64_t           chunk_bytes;
    /* 1 under --stripe-split pool: the stripe is re-cut at every rung, so
     * the walk restarts at its base each time the worker is released (a
     * stale `pos` could sit past a shorter stripe's end).  0 keeps the
     * rev-1 / --targets walk byte for byte. */
    int                pool_mode;
    int                cpu;
    pthread_t          thr;
    volatile int       ready;
    /* THE RUNG (ds 2026-09-03 s3.1).  A worker runs only when the ladder has
     * released IT, not merely when the run is going: N is the x axis, so the
     * other 31 - N workers must sit in the SAME park loop they sit in between
     * cells -- spinning on _mm_pause(), issuing nothing, and holding the
     * package at one all-core turbo point.  Starting only N threads instead
     * would move the clock between rungs and put the turbo ratio in the
     * curve (the `parked` lesson in this directory's README).
     * 1 for every worker in --targets mode, so that path is unchanged. */
    volatile int       active;
    volatile int       parked;        /* 1 = waiting at the go spin loop     */
    volatile uint64_t  lines;         /* cumulative lines DELIVERED (read,
                                       * NT-stored, or FLUSHED back)         */
    volatile uint64_t  seed_lines;    /* WB only: lines dirtied.  Kept apart
                                       * from `lines` on purpose -- equality
                                       * of the two is the kernel's own
                                       * self-check (CSV press_seed_lines),
                                       * and a copy of one field cannot check
                                       * anything.                           */
    /* rsf_bwlat (ds 2026-09-05 s3.3-s3.5): 1 = walk a CHA family through the
     * pool windows instead of the contiguous stripe.  The cursor is re-cut at
     * every rung (hbl_fam_split_workers) while the worker is parked. */
    int                fam_mode;
    hbl_fam_cursor_t   cur;
} __attribute__((aligned(64))) hbl_worker_t;

static volatile uint64_t g_hbl_sink;

/* rsf_bwlat (ds 2026-09-05 s3.3): the --pool-cha pressure pool -- k extra
 * 1 GiB windows, each holding the family of ONE home CHA (X for `same`, Y for
 * `diff`), and the page each window came from so it can be returned. */
static hbl_fwin_t g_pool[HBL_POOL_MAX_WIN];
static bw_buf_t  *g_pool_buf[HBL_POOL_MAX_WIN];
static int        g_npool;
static uint32_t   g_pool_m;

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
        while (!w->ctl->go || !w->active) {
            w->parked = 1;
            if (w->ctl->stop) goto out;
            _mm_pause();
        }
        if (w->parked && w->pool_mode) pos = 0;   /* a fresh rung: new stripe */
        if (w->parked && w->fam_mode) hbl_fam_seek(&w->cur, w->cur.i_start);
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
        if (w->fam_mode) {
            /* THE FAMILY KERNELS (rsf_bwlat, ds 2026-09-05 s3.4.1).  Same
             * instructions as the two stripe kernels below, same sub-batch
             * shape for wb; only the address comes from the Gray cursor.
             * wb flushes with CLFLUSH only -- main() refuses --flush-insn
             * otherwise -- and remembers the sub-batch's 64 addresses so the
             * flush half touches exactly the lines the seed half dirtied. */
            if (w->kind == HBL_PRESS_WB) {
                char *addrs[HBL_VBATCH];
                for (uint64_t base = 0; base + HBL_VBATCH <= chunk_lines;
                     base += HBL_VBATCH) {
                    for (int i = 0; i < HBL_VBATCH; i++) {
                        addrs[i] = hbl_fam_next(&w->cur);
                        *(volatile uint64_t *)addrs[i] = base + (uint64_t)i;
                    }
                    _mm_mfence();
                    w->seed_lines += HBL_VBATCH;
                    for (int i = 0; i < HBL_VBATCH; i++) _mm_clflush(addrs[i]);
                    _mm_mfence();
                    lines_this_chunk += HBL_VBATCH;
                }
            } else if (w->kind == HBL_PRESS_ST) {
                /* st (ds 2026-09-05 rev 4): two 32 B cached stores per line
                 * and NO flush.  The line stays in the RS caches until the
                 * cache evicts it, so the home's RSF keeps an entry for it;
                 * with the whole pool on one CHA that CHA's RSF slice is
                 * over-subscribed and every insert evicts an older entry and
                 * back-invalidates its holder -- the capacity pressure the
                 * wb kernel (seed + CLFLUSH) deliberately avoids. */
                const __m256i pat = _mm256_set1_epi64x(0x5151515151515151LL);
                for (uint64_t i = 0; i + 4 <= chunk_lines; i += 4) {
                    for (int u = 0; u < 4; u++) {
                        __m256i *q = (__m256i *)hbl_fam_next(&w->cur);
                        _mm256_store_si256(q + 0, pat);
                        _mm256_store_si256(q + 1, pat);
                    }
                    lines_this_chunk += 4;
                }
            } else {
                /* rd: two 32 B loads per line, eight accumulator chains, four
                 * lines per unrolled iteration -- the stripe kernel's shape. */
                for (uint64_t i = 0; i + 4 <= chunk_lines; i += 4) {
                    for (int u = 0; u < 4; u++) {
                        const __m256i *v = (const __m256i *)hbl_fam_next(&w->cur);
                        acc[2 * u]     = _mm256_add_epi64(acc[2 * u],
                                                          _mm256_load_si256(v + 0));
                        acc[2 * u + 1] = _mm256_add_epi64(acc[2 * u + 1],
                                                          _mm256_load_si256(v + 1));
                    }
                    lines_this_chunk += 4;
                }
            }
            w->lines += lines_this_chunk;
            goto paced_wait;       /* no stripe `pos` to advance */
        }
        if (w->kind == HBL_PRESS_WB) {
            /* THE SAME-OP KERNEL (ds 2026-09-03 section 3.2).  One sub-batch
             * = HBL_VBATCH lines = exactly the probe's own batch size, and
             * the two steps alternate at that granularity for the same
             * reason the probe separates them: a seed interleaved with a
             * flush would put the next line's RFO inside the previous line's
             * writeback.
             *
             * The seed is an 8 B ORDINARY store, not a full-line one.  A
             * store to a line the core does not own is an RFO read either
             * way -- a full-line store buys nothing here and would stop
             * being the probe's seed.
             *
             * The flushes are NOT fenced line by line.  The probe fences
             * because it is timing one line; this kernel is not timed, and a
             * per-line MFENCE would serialise the stream into a latency
             * measurement instead of a bandwidth one.  The MFENCE at the end
             * of the sub-batch is what keeps the next seed from overlapping
             * this flush burst. */
            char *cw = (char *)(uintptr_t)c;
            for (uint64_t base = 0; base + HBL_VBATCH <= chunk_lines;
                 base += HBL_VBATCH) {
                for (uint64_t i = 0; i < HBL_VBATCH; i++)
                    *(volatile uint64_t *)(cw + (base + i) * HBL_LINE) =
                        base + i;
                _mm_mfence();
                w->seed_lines += HBL_VBATCH;
                switch (w->flush_kind) {
                case HBL_FLUSH_CLFLUSHOPT:
                    for (uint64_t i = 0; i < HBL_VBATCH; i++)
                        __asm__ volatile("clflushopt (%0)" ::
                                         "r"(cw + (base + i) * HBL_LINE)
                                         : "memory");
                    break;
                case HBL_FLUSH_CLWB:
                    for (uint64_t i = 0; i < HBL_VBATCH; i++)
                        __asm__ volatile("clwb (%0)" ::
                                         "r"(cw + (base + i) * HBL_LINE)
                                         : "memory");
                    break;
                default:
                    for (uint64_t i = 0; i < HBL_VBATCH; i++)
                        _mm_clflush(cw + (base + i) * HBL_LINE);
                    break;
                }
                _mm_mfence();
                lines_this_chunk += HBL_VBATCH;
            }
        } else if (w->kind == HBL_PRESS_RD) {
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
        } else if (w->kind == HBL_PRESS_ST) {
            /* st (ds 2026-09-05 rev 4), stripe form for the hash-spread
             * control: plain cached stores, two per line, four lines per
             * iteration, no flush -- the RS keeps the line until eviction. */
            const __m256i pat = _mm256_set1_epi64x(0x5151515151515151LL);
            __m256i *v = (__m256i *)(uintptr_t)c;
            for (uint64_t i = 0; i + 4 <= chunk_lines; i += 4) {
                __m256i *q = v + i * 2;
                _mm256_store_si256(q + 0, pat);
                _mm256_store_si256(q + 1, pat);
                _mm256_store_si256(q + 2, pat);
                _mm256_store_si256(q + 3, pat);
                _mm256_store_si256(q + 4, pat);
                _mm256_store_si256(q + 5, pat);
                _mm256_store_si256(q + 6, pat);
                _mm256_store_si256(q + 7, pat);
                lines_this_chunk += 4;
            }
        } else {
            /* The WRITE kernel: two 32 B non-temporal stores cover one line,
             * so each iteration writes 4 WHOLE lines and no line is ever
             * partially written -- a partial NT store still costs a read.
             * The stored value carries the worker's line index so a later
             * reader could tell the streams apart; nothing reads it today. */
            const __m256i pat = _mm256_set1_epi64x((long long)(uintptr_t)c);
            __m256i *v = (__m256i *)(uintptr_t)c;
            for (uint64_t i = 0; i + 4 <= chunk_lines; i += 4) {
                __m256i *q = v + i * 2;
                _mm256_stream_si256(q + 0, pat);
                _mm256_stream_si256(q + 1, pat);
                _mm256_stream_si256(q + 2, pat);
                _mm256_stream_si256(q + 3, pat);
                _mm256_stream_si256(q + 4, pat);
                _mm256_stream_si256(q + 5, pat);
                _mm256_stream_si256(q + 6, pat);
                _mm256_stream_si256(q + 7, pat);
                lines_this_chunk += 4;
            }
            _mm_sfence();          /* retire the write-combining buffers */
        }
        w->lines += lines_this_chunk;

        pos += w->chunk_bytes;
        if (pos >= w->stripe_bytes) pos = 0;

paced_wait:
        /* Global-deadline pacing.  A park (go=0) breaks the wait within one
         * chunk period.  period == 0 means unpaced: never wait. */
        uint64_t period = w->ctl->period_ns;
        if (period) {
            uint64_t now = now_ns();
            while (now < dl) {
                if (!w->ctl->go || !w->active) break;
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

/* The WB kernel's seed counter, summed the same way.  It exists so the CSV
 * can carry seeded lines BESIDE flushed lines rather than asserting they are
 * equal: if the two ever diverge the kernel stopped being one-seed-one-flush
 * per line, and every per-op ratio in the reducer is then wrong by that
 * factor.  Zero for the rd and NT kernels, which never seed. */
static uint64_t hbl_seed_sum(hbl_worker_t *ws, int n)
{
    uint64_t sum = 0;
    for (int i = 0; i < n; i++) sum += ws[i].seed_lines;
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

/* THE RUNG'S RELEASE (ds 2026-09-03 s3.1): let the first @n workers run flat
 * out and leave the rest parked.  No pacer at all -- period_ns stays 0, so
 * this is the `unpaced` path with a thread count instead of a target.
 *
 * FIRST @n BY CPU NUMBER, which is what the workers array already is (main
 * fills it in ascending pair order).  That placement is NOT uniform on the
 * mesh at small n, and the ds calls it a blind spot rather than fixing it:
 * the alternative -- picking a spread-out subset -- would make the rungs
 * incomparable to each other, because each rung would have a different mesh
 * geometry as well as a different thread count.  The manifest and the CSV
 * record the exact cpu list per rung.  Must be called with workers parked. */
/* THE RUNG'S STRIPES (ds 2026-09-03 rev 2, s2 `stripe`).  Under
 * --stripe-split pool the first @n workers share the WHOLE pressure pool, so a
 * rung's total footprint is the pool whatever @n is.  Why: the LLC's
 * scan-resistant replacement kept a few tens of MiB of rev 1's fixed 128 MiB
 * stripe on chip and the loop re-hit it -- the home iMC counted only
 * 0.75-0.79 read CAS per pressure read at N = 1 (results doc section 7) --
 * and the hit share fell as 1 / (total footprint), not with one stripe's
 * length.  Must be called with the workers parked.  Returns the per-worker
 * stripe length (0 for n = 0). */
static uint64_t hbl_stripe_pool_split(hbl_worker_t *ws, int nworkers, int n,
                                      const char *pool_base,
                                      uint64_t pool_bytes, uint64_t chunk)
{
    if (n > nworkers) n = nworkers;
    if (n <= 0) return 0;
    uint64_t per = pool_bytes / (uint64_t)n;
    per -= per % chunk;
    for (int i = 0; i < n; i++) {
        ws[i].stripe       = pool_base + (uint64_t)i * per;
        ws[i].stripe_bytes = per;
    }
    return per;
}

static void hbl_release_n(hbl_ctl_t *ctl, hbl_worker_t *ws, int nworkers, int n)
{
    if (n > nworkers) n = nworkers;
    if (n < 0) n = 0;
    for (int i = 0; i < nworkers; i++) ws[i].active = (i < n);
    ctl->period_ns = 0;                     /* threads mode never paces */
    ctl->start_ns  = now_ns();
    __atomic_store_n(&ctl->chunk_id, 0, __ATOMIC_RELAXED);
    /* nworkers, not n: the wave divisor only matters when period_ns != 0. */
    ctl->go = (n > 0);
}

/* THE RUNG'S FAMILY RANGES (rsf_bwlat, ds 2026-09-05 s3.5): the pool's flat
 * index space is re-cut over the first @n workers, so a rung's footprint is
 * the whole pool whatever @n is -- the family-walk twin of
 * hbl_stripe_pool_split().  Must be called with the workers parked; returns
 * the per-worker range in LINES. */
static uint64_t hbl_fam_split_workers(hbl_worker_t *ws, int nworkers, int n,
                                      const hbl_fwin_t *fw, int nfw,
                                      uint32_t m, uint64_t chunk_lines)
{
    hbl_fam_cursor_t cs[HBL_MAX_PAIRS];
    memset(cs, 0, sizeof cs);
    uint64_t per = hbl_fam_split(cs, nworkers, n, fw, nfw, m, chunk_lines);
    for (int i = 0; i < nworkers; i++) {
        ws[i].fam_mode = 1;
        if (i < n && n <= nworkers) ws[i].cur = cs[i];
    }
    return per;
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
/* Latency victim                                                      */
/* ------------------------------------------------------------------ */

typedef struct {
    void *const     *ring;          /* chase ring base (slot addresses)      */
    /* 0 = the historical dependent-load chase.  1 = the WRITEBACK probe
     * (E8): seed a batch of lines dirty, untimed, then time CLFLUSH+MFENCE
     * on each one.  Same completion boundary dram_rw_bwlat chose BY
     * MEASUREMENT on 2026-09-01 (SFENCE left the p50 at the timer floor
     * while the write CAS stayed at 1.34/op: the writeback happened outside
     * the interval).  One sample is ONE line, so `hops` is 1 and there is no
     * per-hop divisor. */
    int              op_wr;
    /* THE WRITE PROBE MUST NOT USE `ring`.  A ring slot HOLDS the address of
     * the next slot -- that is the permutation -- so storing through
     * ring[s] overwrites the chase itself and the next pass dereferences the
     * pattern.  Measured: an immediate SIGSEGV.  The write path therefore
     * addresses the SAME buffer by line index instead. */
    char            *buf;           /* victim buffer base (= the ring's)     */
    uint64_t         nlines;        /* buffer bytes / 64, a power of two     */
    unsigned         hops;
    uint64_t         slots;         /* ring slots (power of two, = n)         */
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
    uint64_t         frame;         /* op_wr: the empty MFENCE bracket, ticks */
    double           active_t0, active_t1;   /* wall seconds, monotonic     */
    uint64_t         ticks[HBL_MAX_SAMPLES]; /* raw TSC ticks per sample    */

    /* ================= THE THREAD LADDER's probe (ds 2026-09-03) =========
     * Everything below is inert unless vop >= HBL_VOP_RD.  The chase and the
     * wb probe above are untouched, so a `--targets` run is the same program
     * it was. */
    int              vop;           /* HBL_VOP_*; CHASE/WB = the old paths   */
    /* THE FAMILY: every line the probe touches, and all of them on CHA X.
     * Walked in Gray-code order, which costs ONE xor per step -- consecutive
     * Gray codes differ in exactly one bit, so
     *     addr(i+1) = addr(i) ^ basis[ctz(i+1)]
     * and the address arithmetic never touches memory.  A precomputed table
     * of 2^19 addresses would be 4 MiB of pointer chasing beside the probe's
     * own line and would put its misses inside the untimed half. */
    const plat_walk_t *fam;
    char            *win_va;        /* the 1 GiB window's virtual base       */
    uint64_t         win_pa;        /* ... and its physical base             */
    uint32_t         fam_mask;      /* (1 << fam->m) - 1                     */
    uint32_t         fam_i;         /* Gray index, wraps at 2^m              */
    uint64_t         fam_pa;        /* the current member                    */
    /* The histogram IS the distribution here: the throttle is gone, so a 2 s
     * window holds millions of samples and no array can hold them. */
    uint32_t        *hist;          /* HBL_HIST_N bins of 1 ns               */
    uint64_t         hist_n;        /* samples entered                       */
    double           hist_sum_ns;   /* for the mean                          */
    uint64_t         hist_over;     /* samples past the last bin             */
    /* rsf_bwlat (ds 2026-09-05 s3.4.2): the RS write probe's two halves.
     * NULL for every other kernel.  The main histogram above holds the sum. */
    uint32_t        *hist_rfo, *hist_wb;
    uint64_t         hist_rfo_n, hist_wb_n, hist_rfo_over, hist_wb_over;
    double           hist_rfo_sum, hist_wb_sum;
    /* ORDER, which a histogram destroys and which is the whole burst
     * question: every raw_k-th sample, in measurement order. */
    uint32_t        *raw;
    uint32_t         raw_n;
    uint32_t         raw_k;         /* 0 = keep nothing                      */
    uint64_t         lines;         /* lines the probe DELIVERED this pass   */
    double           ns_per_tick;   /* 1 / tsc_per_ns, hoisted out of the loop*/
    int              measure_frame; /* set by victim_launch, cleared by the
                                     * thread once it has re-measured        */
    /* ---- the WC-BUFFER RECYCLING PROBE (ds 2026-09-04 s3 item 4) --------
     * 0 = the ordinary one-line-per-fence NT probe.  k > 0 = time a BURST of
     * k distinct lines with no fence between them and one MFENCE after the
     * last, so the burst holds k write-combining buffers at once.  Below the
     * number of buffers the burst costs k issues plus one drain; above it,
     * line K+1 cannot allocate until the oldest buffer has been pulled, so
     * the burst advances at the RECYCLING RATE and the slope past the knee
     * times the knee is how long one buffer lives.
     *
     * It is the NT kernel -- every cfg->vop == HBL_VOP_NT test elsewhere
     * still applies -- so it rides on a flag rather than a sixth vop. */
    int              burst_k;
    uint64_t         bursts;        /* completed bursts this pass            */
    /* HOW MANY BURSTS THIS PASS MAY ISSUE, 0 = no limit.  The family has
     * 2^m lines and a burst consumes k of them, so past family_lines / k
     * bursts the walk repeats and two bursts could land on one line -- which
     * would let their write-combining buffers merge and the burst would no
     * longer hold k of them (ds s9 item 19).
     *
     * ONE window_s CANNOT be no-wrap for every k: the budget falls by the
     * same factor k rises, 64x across the ds's list.  So the CO-RUN window is
     * capped by BURSTS instead and the probe goes quiet for the rest of it;
     * the pressure keeps running, so `achieved` still covers the whole
     * window, and probe_lines records how much of it the probe was in.  The
     * SOLO passes are NOT capped -- they need cfg.samples to complete and
     * they are the baseline, not the measurement. */
    uint64_t         burst_cap;
    /* HOW MANY TIMES THE FAMILY WRAPPED.  Two bursts on one line could merge
     * in the write-combining buffer and then the burst no longer holds k
     * buffers (ds s9 item 19).  The runner sizes the window so this stays 0;
     * the probe COUNTS it rather than truncating, because a silently short
     * window would move the knee and the knee is the measurement. */
    uint64_t         burst_wraps;
} hbl_victim_t;

/* How many bursts of @k distinct lines a family of @family_lines can supply
 * before it repeats, and how long a window that many bursts fills.
 *
 * PURE, and exported for the runner's window sizing and for its unit test.
 * @ns_per_burst is the caller's estimate of one burst's cost -- the plan only
 * has to be right to a factor, because the point is to keep the window on the
 * safe side of the wrap and not to predict the answer. */
static uint64_t hbl_burst_plan(uint64_t family_lines, int k,
                               double ns_per_burst, double *window_s_out)
{
    if (k <= 0 || family_lines < (uint64_t)k) {
        if (window_s_out) *window_s_out = 0.0;
        return 0;
    }
    const uint64_t max_bursts = family_lines / (uint64_t)k;
    if (window_s_out)
        *window_s_out = (double)max_bursts * ns_per_burst * 1e-9;
    return max_bursts;
}

/* Where the family's current member lives, and step to the next one.
 * The wrap at 2^m restarts at base rather than continuing into reflected
 * Gray: basis[m] does not exist, and a family that walked off its own
 * dimension would leave CHA X silently. */
static inline char *hbl_fam_step(hbl_victim_t *v)
{
    char *va = v->win_va + (v->fam_pa - v->win_pa);
    uint32_t i1 = v->fam_i + 1;
    if (i1 > v->fam_mask) { v->fam_i = 0; v->fam_pa = v->fam->base; }
    else { v->fam_pa ^= v->fam->basis[__builtin_ctz(i1)]; v->fam_i = i1; }
    return va;
}

/* One FRAME-CORRECTED sample into one of the side histograms (no raw vector,
 * no line count: the main histogram owns both). */
static inline void hbl_sample_into(uint32_t *h, uint64_t *n, double *sum,
                                   uint64_t *over, uint64_t ticks, double npt)
{
    if (!h) return;
    double ns = (double)ticks * npt;
    uint32_t b;
    if (ns >= (double)HBL_HIST_BINS) { b = HBL_HIST_BINS; (*over)++; }
    else                             { b = (uint32_t)ns; }
    h[b]++;
    *sum += ns;
    (*n)++;
}

/* One timed line into the histogram, the mean and (every raw_k-th) the
 * ordered vector.  @ticks is RAW; the empty-fence frame comes off here, once,
 * so every consumer of the histogram sees the same corrected quantity. */
static inline void hbl_sample(hbl_victim_t *v, uint64_t ticks)
{
    uint64_t t = (ticks > v->frame) ? (ticks - v->frame) : 0;
    double ns = (double)t * v->ns_per_tick;
    uint32_t b;
    if (ns >= (double)HBL_HIST_BINS) { b = HBL_HIST_BINS; v->hist_over++; }
    else                             { b = (uint32_t)ns; }
    v->hist[b]++;
    v->hist_sum_ns += ns;
    if (v->raw_k && (v->hist_n % v->raw_k) == 0 && v->raw_n < HBL_RAW_POINTS)
        v->raw[v->raw_n++] = (ns >= 4294967295.0) ? 0xFFFFFFFFu : (uint32_t)ns;
    v->hist_n++;
    v->lines++;
}

/* The EMPTY BRACKET on this core: rdtscp + fence + rdtscp with no memory
 * operation between them, median of 4096.  Measured on the PROBE THREAD, once
 * per pass, because it is a property of the core's current state (frequency,
 * what else is resident) and not a constant of the binary.  @mf selects the
 * fence the pass will actually use, so the frame and the samples cancel. */
static uint64_t hbl_frame_measure(int mfence)
{
    /* CALLED ON THE PROBE THREAD, and it reaches plat_dist_q_u64() -> the
     * global sample sink.  That is safe only because of WHEN it runs: the
     * parent sets go=1 and then does nothing but sleep and sum worker
     * counters until it has stopped this pass, so the two never touch the
     * sink at the same time.  A future change that made the parent write a
     * sample record while a pass is live would break that. */
    static uint64_t fr[4096];
    for (int i = 0; i < 4096; i++) fr[i] = 0;          /* pre-touch */
    for (int i = 0; i < 4096; i++) {
        uint64_t t0 = host_tsc_begin();
        if (mfence) _mm_mfence(); else _mm_lfence();
        fr[i] = host_tsc_end(t0);
    }
    double q[1] = { 0.50 }, out[1] = { 0 };
    plat_dist_q_u64(fr, 4096, q, out, 1);
    return (uint64_t)out[0];
}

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
        /* THE FRAME IS PER PASS AND ON THIS CORE (ds 2026-09-03 s3.3).  It is
         * measured before the first sample of the pass, with the fence the
         * pass will use, so the empty bracket the samples subtract is this
         * core's, at this frequency, now. */
        if (v->measure_frame) {
            v->frame = hbl_frame_measure(v->vop != HBL_VOP_RD);
            v->measure_frame = 0;
        }
        if (v->vop >= HBL_VOP_RD) {
            /* ============ THE THREAD LADDER's serialized probe ============
             * One line in flight at a time: the operation, then the fence
             * that waits for it, inside an rdtscp bracket.  Same instructions
             * as the pressure kernel of the same name -- that is what
             * "self-load" means here (ds s0) -- and no throttle: this probe
             * is one more thread of the same stream and runs the whole
             * window. */
            __m256i pacc = _mm256_setzero_si256();
            const __m256i pat = _mm256_set1_epi64x((long long)(uintptr_t)v);
            v->active_t0 = now_s();
            while (!v->stop) {
                if (v->vop == HBL_VOP_RD) {
                    for (int k = 0; k < HBL_VBATCH && !v->stop; k++) {
                        const __m256i *q = (const __m256i *)hbl_fam_step(v);
                        /* TWO 32 B loads cover the line, exactly as the rd
                         * pressure kernel does.  They are ONE memory request:
                         * the first misses, the second hits the fill buffer.
                         * LFENCE is what makes the pair serialized -- without
                         * it the next iteration's load would already be in
                         * flight and the bracket would time a pipeline, not a
                         * line. */
                        uint64_t t0 = host_tsc_begin();
                        __m256i x0 = _mm256_load_si256(q + 0);
                        __m256i x1 = _mm256_load_si256(q + 1);
                        _mm_lfence();
                        uint64_t t = host_tsc_end(t0);
                        pacc = _mm256_add_epi64(pacc,
                                   _mm256_add_epi64(x0, x1));
                        hbl_sample(v, t);
                    }
                } else if (v->vop == HBL_VOP_NT && v->burst_k > 0) {
                    /* ====== THE WC-BUFFER RECYCLING PROBE (ds s3 item 4) ==
                     * k DISTINCT lines, two 32 B streaming stores each, NO
                     * fence between lines, ONE MFENCE after the k-th, one
                     * rdtscp bracket around the whole burst.
                     *
                     * The lines must be distinct WITHIN the burst or the
                     * write-combining buffers merge and the burst holds fewer
                     * than k of them; the Gray walk gives that for any
                     * k <= the family size.  ACROSS bursts the family may
                     * wrap, and that is counted (burst_wraps) rather than
                     * prevented here -- the runner sizes the window.
                     *
                     * The MFENCE at the end waits for the LAST line's GO, so
                     * it is a constant intercept and not part of the slope;
                     * hbl_sample() takes the same empty-MFENCE frame off as
                     * the one-line probe, which is why the two are on one
                     * axis at all. */
                    const int bk = v->burst_k;
                    for (int b = 0; b < HBL_VBATCH && !v->stop; b++) {
                        if (v->burst_cap && v->bursts >= v->burst_cap) {
                            /* The family's budget is spent.  Spin out the
                             * rest of the window rather than parking: the
                             * pass ends when the parent stops it, and a
                             * thread that returned early would race the
                             * parent's histogram read. */
                            _mm_pause();
                            continue;
                        }
                        /* A REPEAT is a burst ISSUED into a family this pass
                         * has already consumed whole -- counted in LINES,
                         * because the cursor is not reset between passes and
                         * so a pass need never pass through index 0 at all.
                         * Two earlier forms were wrong on the first live
                         * smoke: "the cursor wrapped during the burst" counts
                         * the budget landing exactly (one wrap in every
                         * cell), and "the burst starts at index 0" misses
                         * every pass that starts mid-family (zero wraps in
                         * six cells of seven, for the same run).  With the
                         * cap armed this cannot fire at all, which is the
                         * point; the solo and recovery passes are uncapped
                         * and it counts their repeats honestly. */
                        if ((uint64_t)v->bursts * (uint64_t)bk
                                >= (uint64_t)v->fam_mask + 1)
                            v->burst_wraps++;
                        uint64_t t0 = host_tsc_begin();
                        for (int j = 0; j < bk; j++) {
                            __m256i *q = (__m256i *)hbl_fam_step(v);
                            _mm256_stream_si256(q + 0, pat);
                            _mm256_stream_si256(q + 1, pat);
                        }
                        _mm_mfence();
                        uint64_t t = host_tsc_end(t0);
                        hbl_sample(v, t);
                        /* ONE SAMPLE IS k LINES here, so the delivered-line
                         * count -- which is what probe_gib_s and the CSV's
                         * probe_lines are built from -- must be corrected.
                         * hbl_sample() already added the one it adds for
                         * every sample. */
                        v->lines += (uint64_t)(bk - 1);
                        v->bursts++;
                    }
                } else if (v->vop == HBL_VOP_NT) {
                    for (int k = 0; k < HBL_VBATCH && !v->stop; k++) {
                        __m256i *q = (__m256i *)hbl_fam_step(v);
                        /* MFENCE, not SFENCE: the bracket must close when the
                         * store is GLOBALLY OBSERVED (the CHA has taken it),
                         * and whether SFENCE waits that long is exactly what
                         * gate G-fence decides at run time.  The y axis of
                         * this curve is "core sees the NT store complete",
                         * which is NOT "the data reached the media" -- ds
                         * s10 blind spot 12. */
                        uint64_t t0 = host_tsc_begin();
                        _mm256_stream_si256(q + 0, pat);
                        _mm256_stream_si256(q + 1, pat);
                        _mm_mfence();
                        uint64_t t = host_tsc_end(t0);
                        hbl_sample(v, t);
                    }
                } else if (v->vop == HBL_VOP_WRRFO) {
                    /* THE RS WRITE PROBE (ds 2026-09-05 s3.4.2).  One COLD
                     * line: store -> MFENCE (the RFO completes -- ownership
                     * and data have arrived, and the home's RSF insert is
                     * inside this bracket) -> CLFLUSH -> MFENCE (the writeback
                     * lands).  Three rdtscp, two halves, one sum; each half
                     * takes the empty-MFENCE frame off once.  The RFO is timed
                     * and not only the flush because the RSF is updated at the
                     * RFO and a CLFLUSH does not prune it (lazy maintenance):
                     * a flush-only probe would never see the RSF's work. */
                    for (int k = 0; k < HBL_VBATCH && !v->stop; k++) {
                        volatile uint64_t *pp =
                            (volatile uint64_t *)hbl_fam_step(v);
                        uint64_t t0 = host_tsc_begin();
                        *pp = (uint64_t)k;
                        _mm_mfence();
                        uint64_t d_rfo = host_tsc_end(t0);
                        uint64_t t1 = host_tsc_begin();
                        _mm_clflush((const void *)pp);
                        _mm_mfence();
                        uint64_t d_wb = host_tsc_end(t1);
                        uint64_t r = (d_rfo > v->frame) ? d_rfo - v->frame : 0;
                        uint64_t w = (d_wb  > v->frame) ? d_wb  - v->frame : 0;
                        hbl_sample_into(v->hist_rfo, &v->hist_rfo_n,
                                        &v->hist_rfo_sum, &v->hist_rfo_over,
                                        r, v->ns_per_tick);
                        hbl_sample_into(v->hist_wb, &v->hist_wb_n,
                                        &v->hist_wb_sum, &v->hist_wb_over,
                                        w, v->ns_per_tick);
                        /* The main histogram is the SUM.  hbl_sample() takes
                         * the frame off once more, so hand it the corrected
                         * sum plus one frame and the two corrections meet. */
                        hbl_sample(v, r + w + v->frame);
                    }
                } else {                                   /* HBL_VOP_WB */
                    /* SEED THE WHOLE SUB-BATCH FIRST, THEN TIME IT.  Byte for
                     * byte the wb pressure kernel, and interleaving the two
                     * would put the next line's RFO inside the previous
                     * line's timed writeback. */
                    uint32_t i0 = v->fam_i;
                    uint64_t pa0 = v->fam_pa;
                    for (int k = 0; k < HBL_VBATCH; k++)
                        *(volatile uint64_t *)hbl_fam_step(v) = (uint64_t)k;
                    _mm_mfence();
                    v->fam_i = i0; v->fam_pa = pa0;
                    for (int k = 0; k < HBL_VBATCH && !v->stop; k++) {
                        volatile void *pp = hbl_fam_step(v);
                        uint64_t t0 = host_tsc_begin();
                        _mm_clflush((const void *)pp);
                        _mm_mfence();
                        uint64_t t = host_tsc_end(t0);
                        hbl_sample(v, t);
                    }
                }
                v->nsamples = v->hist_n;
            }
            v->nsamples = v->hist_n;
            g_hbl_sink += (uint64_t)_mm256_extract_epi64(pacc, 0)
                        + (uint64_t)_mm256_extract_epi64(pacc, 1);
            v->active_t1 = now_s();
            v->go = 0;
            continue;
        }
        while (!v->stop) {
            uint64_t n = v->nsamples;
            if (n == 0) v->active_t0 = now_s();
            if (v->op_wr) {
                /* SEED THE WHOLE BATCH FIRST, then time the whole batch.
                 * Interleaving them would put the next line's RFO inside the
                 * previous line's timed interval; rw_wprobe.c seeds a slice
                 * and then walks it for the same reason.  The seeding store
                 * is an ordinary (RFO) store and is DELIBERATELY untimed --
                 * this probe publishes what a WRITEBACK costs, not what a
                 * store costs. */
                uint64_t k0 = v->k;
                int nb = HBL_VBATCH;
                if (n + (uint64_t)nb > HBL_MAX_SAMPLES)
                    nb = (int)(HBL_MAX_SAMPLES - n);
                for (int k = 0; k < nb; k++) {
                    uint64_t li = ((k0 + (uint64_t)k) * HBL_START_STRIDE)
                                  & (v->nlines - 1);
                    volatile uint64_t *p =
                        (volatile uint64_t *)(v->buf + li * HBL_LINE);
                    *p = (uint64_t)(k0 + (uint64_t)k);
                }
                _mm_mfence();
                for (int k = 0; k < nb && !v->stop; k++) {
                    uint64_t li = ((k0 + (uint64_t)k) * HBL_START_STRIDE)
                                  & (v->nlines - 1);
                    volatile uint64_t *p =
                        (volatile uint64_t *)(v->buf + li * HBL_LINE);
                    uint64_t t0 = host_tsc_begin();
                    _mm_clflush((const void *)p);
                    _mm_mfence();
                    uint64_t t = host_tsc_end(t0);
                    v->ticks[n++] = (t > v->frame) ? (t - v->frame) : 0;
                    v->k++;
                }
            } else
            for (int k = 0; k < HBL_VBATCH && n < HBL_MAX_SAMPLES && !v->stop;
                 k++) {
                host_op_result_t r;
                /* Each sample starts at a different cycle position
                 * (k*STRIDE mod n, n power of two).  A chase from a fixed
                 * start always revisits the same 256 lines, which stay L1
                 * resident and never reach DRAM; spread starts make the
                 * union of all samples cover the whole ring, so the chase
                 * is a real DRAM queue probe (>LLC ring, cas/hop witness
                 * ~0.7-0.8). */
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
/* ===================== THE PEER TOUCHER (ntw_nail ds 2026-09-05) ==========
 * Not a pressure worker and not a probe: one thread on the OTHER socket that
 * walks the probe's own family, half a family out of phase, in batches of
 * `depth` independent loads, and in `stale` mode CLFLUSHOPTs the batch
 * behind them.  It runs in exactly two windows of a cell -- press_only (the
 * peer alone, the probe parked) and co_run (probe + peer) -- so the solo
 * passes stay the probe alone and delta_p50 = co_run - solo is the peer's
 * effect.  Its line count per window is what the coverage gate (ds s5
 * `peer_cover`) reads; the state it puts the lines in is witnessed by the
 * counters (S0's IPQ residency), never assumed. */
#define HBL_PEER_NONE  0
#define HBL_PEER_HOLD  1
#define HBL_PEER_STALE 2
#define HBL_PEER_MAX_DEPTH 16
typedef struct {
    pthread_t          thr;
    int                cpu;
    int                mode;         /* HBL_PEER_HOLD | HBL_PEER_STALE     */
    int                depth;        /* loads in flight per batch          */
    volatile int       ready;
    volatile int       waiting;      /* 1 = parked at the go spin loop     */
    volatile int       stop;         /* per-window                         */
    volatile int       quit;         /* permanent                          */
    volatile int       go;
    const plat_walk_t *fam;          /* the PROBE's family, read-only      */
    char              *win_va;
    uint64_t           win_pa;
    uint32_t           fam_mask, fam_i;
    uint64_t           fam_pa;
    volatile uint64_t  lines;        /* lines touched since the thread began */
    uint64_t           sink;         /* keeps the loads alive              */
} hbl_peer_t;
static hbl_peer_t g_peer;

/* The same Gray walk as hbl_fam_step(), on the peer's own cursor. */
static inline char *hbl_peer_step(hbl_peer_t *p)
{
    char *va = p->win_va + (p->fam_pa - p->win_pa);
    uint32_t i1 = p->fam_i + 1;
    if (i1 > p->fam_mask) { p->fam_i = 0; p->fam_pa = p->fam->base; }
    else { p->fam_pa ^= p->fam->basis[__builtin_ctz(i1)]; p->fam_i = i1; }
    return va;
}

/* The NUMA node a cpu sits on, from sysfs (the cpu directory carries one
 * `nodeN` link); -1 when it cannot be read.  Recorded in the manifest so the
 * peer's socket is a fact of the run, not of the runner's table. */
static int hbl_cpu_node(int cpu)
{
    char path[96];
    for (int n = 0; n < 8; n++) {
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/node%d", cpu, n);
        if (access(path, F_OK) == 0) return n;
    }
    return -1;
}

static void *hbl_peer_fn(void *argp)
{
    hbl_peer_t *p = argp;
    (void)plat_cpu_pin_and_ramp(p->cpu);
    p->ready = 1;
    for (;;) {
        while (!p->go) {
            p->waiting = 1;
            if (p->quit) return NULL;
            _mm_pause();
        }
        p->waiting = 0;
        while (!p->stop) {
            char *va[HBL_PEER_MAX_DEPTH];
            uint64_t acc = 0;
            /* `depth` independent loads: the addresses come from the walk
             * (no memory), so the core issues them back to back and the
             * misses overlap -- that, not a fence, is what makes the peer
             * faster than a serialized probe. */
            for (int k = 0; k < p->depth; k++) {
                va[k] = hbl_peer_step(p);
                acc += *(volatile uint64_t *)va[k];
            }
            if (p->mode == HBL_PEER_STALE) {
                /* CLFLUSHOPT, not CLFLUSH: weakly ordered, so the batch
                 * drains in parallel; one SFENCE closes it.  A clean line's
                 * flush writes nothing back and leaves the home's directory
                 * bits as they are -- which is the point of this mode
                 * (d2c_return_path, --i-construct: a plain flush never
                 * rewrites the directory). */
                for (int k = 0; k < p->depth; k++)
                    __asm__ volatile("clflushopt (%0)" :: "r"(va[k]) : "memory");
                _mm_sfence();
            }
            p->sink += acc;
            p->lines += (uint64_t)p->depth;
        }
        p->go = 0;
    }
}

static void peer_launch(hbl_peer_t *p)
{
    if (p->mode == HBL_PEER_NONE) return;
    p->waiting = 0;
    p->stop = 0;
    p->go = 1;
}

/* Returns 0 when it parked, -1 on timeout. */
static int peer_park(hbl_peer_t *p)
{
    if (p->mode == HBL_PEER_NONE) return 0;
    p->stop = 1;
    double t0 = now_s();
    while (!p->waiting && now_s() - t0 < HBL_VICTIM_TIMEOUT_S) sleepf(0.001);
    return p->waiting ? 0 : -1;
}

static void victim_launch(hbl_victim_t *v, int min_samples)
{
    v->min_samples = min_samples;
    v->active_t0 = v->active_t1 = 0.0;
    __atomic_store_n(&v->nsamples, 0, __ATOMIC_RELAXED);
    /* CLEAR `waiting` HERE, not in the thread.  victim_stop_wait() polls it,
     * and if the launcher left the PREVIOUS pass's flag set a stop issued
     * before the thread had woken would be satisfied instantly -- the parent
     * would then read (and rewrite) the histogram under a running probe. */
    v->waiting = 0;
    /* THE HISTOGRAM AND THE ORDERED VECTOR ARE PER PASS.  Zeroing 1 MiB costs
     * ~50 us on the probe core, which is why it happens HERE and not inside
     * the sampling loop: the pass has not started yet, so it cannot be
     * mistaken for the probe's own latency. */
    if (v->hist) {
        memset(v->hist, 0, (size_t)HBL_HIST_N * sizeof *v->hist);
        v->hist_n = 0; v->hist_over = 0; v->hist_sum_ns = 0.0;
        v->raw_n = 0; v->lines = 0;
        v->measure_frame = 1;
        /* Per pass too (ds 2026-09-04 s3 item 4): the burst count is the
         * denominator of the G-burst identity, so a count carried over from
         * the solo pass would make ALL_REQUESTS/burst come out low and the
         * gate would pass a merged burst. */
        v->bursts = 0; v->burst_wraps = 0;
        if (v->hist_rfo) {
            memset(v->hist_rfo, 0, (size_t)HBL_HIST_N * sizeof *v->hist_rfo);
            memset(v->hist_wb,  0, (size_t)HBL_HIST_N * sizeof *v->hist_wb);
            v->hist_rfo_n = v->hist_wb_n = 0;
            v->hist_rfo_over = v->hist_wb_over = 0;
            v->hist_rfo_sum = v->hist_wb_sum = 0.0;
        }
    }
    v->stop = 0;
    v->go = 1;
}

/* Stop the current pass and wait until the thread parks.  Returns 0 when it
 * parked, -1 on timeout -- and the caller MUST act on -1: everything after it
 * (victim_dist, the histogram write, the next launch's memset) touches state
 * the probe thread is still writing. */
static int victim_stop_wait(hbl_victim_t *v)
{
    v->stop = 1;
    double t0 = now_s();
    while (!v->waiting && now_s() - t0 < HBL_VICTIM_TIMEOUT_S) sleepf(0.001);
    return v->waiting ? 0 : -1;
}

/* Distribution over the victim's current sample set. */
typedef struct {
    double   p50, p95, p99, mean;
    /* -1 outside threads mode: the chase path keeps four numbers and the
     * quartiles were never computed for it, and an empty CSV cell is what a
     * reader must see rather than a plausible zero. */
    double   p25, p75;
    /* rsf_bwlat: the wr_rs probe's two halves; -1 for every other kernel. */
    double   rfo_mean, rfo_p25, rfo_p50, rfo_p75;
    double   wb_mean,  wb_p25,  wb_p50,  wb_p75;
    uint64_t nsamples;
} dist_summary_t;

/* Which cell the passes below belong to, e.g. "c7.t.rep1".  Set once per cell
 * by run_target_cell(); it names both this cell's histogram records and its
 * raw vectors, so the two artifacts join on it. */
static char g_cell_tag[96] = "cNA";

/* The quantile of a 1 ns histogram: the first bin whose cumulative count
 * reaches @frac of the total, reported at the bin's MIDPOINT.  The overflow
 * bin answers HBL_HIST_BINS, which is a floor and is flagged as such by
 * hist_over in the raw log rather than silently reported as a number. */
static double hist_q(const uint32_t *h, uint64_t n, double frac)
{
    if (!h || n == 0) return -1.0;
    uint64_t want = (uint64_t)(frac * (double)n);
    if (want >= n) want = n - 1;
    uint64_t cum = 0;
    for (uint32_t b = 0; b < HBL_HIST_N; b++) {
        cum += h[b];
        if (cum > want) return (double)b + 0.5;
    }
    return (double)HBL_HIST_BINS;
}

/* Write one 1 ns histogram TRIMMED: bins 0..hi as nanoseconds, the LAST value
 * the >= 262 144 ns overflow count (the index label says so).  Lossless, and
 * ~99.5 % smaller than the 1 MiB array.  @suffix NULL = the main histogram
 * (`<tag>.<pass>.hist`), else `<tag>.<pass>.<suffix>.hist`. */
static void hbl_hist_write(uint32_t *h, uint64_t n, const char *tag,
                           const char *pass, const char *suffix)
{
    if (!h || !n) return;
    char stem[160];
    uint32_t hi = 0;
    for (uint32_t b = 0; b < HBL_HIST_BINS; b++)
        if (h[b]) hi = b;
    /* h[hi+1] is a zero bin by the definition of hi, so it is the one slot
     * the overflow count can borrow without a second copy of a megabyte-sized
     * array. */
    uint32_t slot = hi + 1;
    uint32_t save = h[slot];
    h[slot] = h[HBL_HIST_BINS];
    if (suffix) snprintf(stem, sizeof(stem), "%s.%s.%s.hist", tag, pass, suffix);
    else        snprintf(stem, sizeof(stem), "%s.%s.hist", tag, pass);
    (void)plat_samples_raw_u32(stem, h, (size_t)slot + 1);
    h[slot] = save;
}

static void victim_dist(hbl_victim_t *v, dist_summary_t *out, const char *pass)
{
    out->rfo_mean = out->rfo_p25 = out->rfo_p50 = out->rfo_p75 = -1.0;
    out->wb_mean  = out->wb_p25  = out->wb_p50  = out->wb_p75  = -1.0;
    if (v->vop >= HBL_VOP_RD) {
        /* THE HISTOGRAM PATH (ds 2026-09-03 s3.3).  Every sample of the pass
         * is in it; the ordered vector beside it is a decimation, not the
         * distribution.  Both are written under the cell tag so the two join
         * on one key. */
        uint64_t n = v->hist_n;
        /* TRIM THE TAIL OF ZEROS.  The array is 262 145 bins because a
         * pathological sample must have somewhere to land, but a healthy DRAM
         * latency lives in the first few thousand nanoseconds, so the file is
         * ~99.5 % zeros.  Writing it whole costs 1 MiB per pass, three passes
         * per cell, 39 cells per run, 37 runs -- 5.4 GB, on a box with 19 GB
         * free.  The trimmed file is LOSSLESS: bins 0..n-2 are ns 0..n-2 and
         * the LAST value is the >= 262 144 ns overflow count, which is what
         * the index label says. */
        plat_samples_label("%s pass=%s vop=%d frame=%llu over=%llu "
                           "fmt=hist1ns_trimmed_last_is_overflow",
                           g_cell_tag, pass, v->vop,
                           (unsigned long long)v->frame,
                           (unsigned long long)v->hist_over);
        if (n) {
            hbl_hist_write(v->hist, n, g_cell_tag, pass, NULL);
            if (v->raw_n) {
                char stem[128];
                snprintf(stem, sizeof(stem), "%s.%s", g_cell_tag, pass);
                (void)plat_samples_raw_u32(stem, v->raw, (size_t)v->raw_n);
            }
        }
        if (v->vop == HBL_VOP_WRRFO && v->hist_rfo && v->hist_wb) {
            hbl_hist_write(v->hist_rfo, v->hist_rfo_n, g_cell_tag, pass, "rfo");
            hbl_hist_write(v->hist_wb,  v->hist_wb_n,  g_cell_tag, pass, "wb");
            out->rfo_p25  = hist_q(v->hist_rfo, v->hist_rfo_n, 0.25);
            out->rfo_p50  = hist_q(v->hist_rfo, v->hist_rfo_n, 0.50);
            out->rfo_p75  = hist_q(v->hist_rfo, v->hist_rfo_n, 0.75);
            out->rfo_mean = v->hist_rfo_n ? v->hist_rfo_sum / (double)v->hist_rfo_n : -1.0;
            out->wb_p25   = hist_q(v->hist_wb, v->hist_wb_n, 0.25);
            out->wb_p50   = hist_q(v->hist_wb, v->hist_wb_n, 0.50);
            out->wb_p75   = hist_q(v->hist_wb, v->hist_wb_n, 0.75);
            out->wb_mean  = v->hist_wb_n ? v->hist_wb_sum / (double)v->hist_wb_n : -1.0;
        }
        out->p50  = hist_q(v->hist, n, 0.50);
        out->p95  = hist_q(v->hist, n, 0.95);
        out->p99  = hist_q(v->hist, n, 0.99);
        out->p25  = hist_q(v->hist, n, 0.25);
        out->p75  = hist_q(v->hist, n, 0.75);
        out->mean = n ? v->hist_sum_ns / (double)n : -1.0;
        out->nsamples = n;
        return;
    }
    out->p25 = out->p75 = -1.0;
    uint64_t n = v->nsamples;
    double q[3] = { 0.50, 0.95, 0.99 }, qt[3];

    /* KEEP THE SAMPLES, NOT JUST FOUR NUMBERS.  Four is what this probe used
     * to write out of up to 65 536, and a percentile nobody asked for at run
     * time then cost a hardware re-run (doc/opened_issues/
     * sample_data_discarded.md).  Two artifacts now survive each pass: the
     * sparse histogram plat_stats.c captures on its own, and -- because ORDER
     * is the one thing a histogram cannot give back -- the vector itself, in
     * measurement order, under raw_datadir/.  Values are TSC TICKS FOR A
     * WHOLE SAMPLE (cfg->hops chase hops); the manifest's tsc_per_ns and
     * victim_hops are what turn them into ns per hop. */
    plat_samples_label("%s pass=%s hops=%u", g_cell_tag, pass, v->hops);
    if (n) {
        char stem[128];
        snprintf(stem, sizeof(stem), "%s.%s", g_cell_tag, pass);
        (void)plat_samples_raw_u64(stem, v->ticks, (size_t)n);
    }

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
/* Counters                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t cas_rd, cas_wr;
    uint64_t tor_ins[2], tor_occ[2];   /* per socket, cumulative             */
    uint64_t cha_ev2[2], cha_ev3[2];   /* group slots 2/3, per socket        */
    uint64_t rpq_ins, rpq_occ, wpq_ins, wpq_occ; /* mem-socket iMC queue     */
    bw_vcore_res_t vc;                 /* victim-core pair, cumulative       */
    /* The HOME socket's M2M boxes (E2, ds 2026-09-02 s11): slot 0
     * DIRECTORY_LOOKUP.ANY, 1 DIRECTORY_UPDATE (every transition, hit+miss),
     * 2 IMC_READS.ALL, 3 IMC_WRITES.ALL, summed over the socket's boxes.
     * The directory pair is what says whether the stream this cell runs pays
     * a per-line directory WRITE at the home -- the difference between the
     * two far-DRAM ceilings the Path 4 text has to explain. */
    uint64_t m2m[4];
    /* The cross-socket segment's two ends (ds 2026-09-04 s5.1 rows U1-U6),
     * each summed over that handle's boxes -- three UPI links per package,
     * so a "socket's Tx" is the sum of three boxes and not one of them. */
    uint64_t upi_r[4], upi_h[4];
    /* The PRESSURE cores' four core slots, summed over the cores this rung
     * released.  Not a per-core vector: bw_core_pend_read() aggregates, and
     * a per-core figure would need one bw_vcore_t per core (bw_pmon.h). */
    uint64_t press_c[4];
    int      imc_ok, tor_ok, rpq_ok, vc_ok, m2m_ok;
    int      upi_r_ok, upi_h_ok, press_ok;
} witness_t;

/* ------------------------------------------------------------------ */
/* Per-CHA readout (ds 2026-09-03 s5.1)                                */
/* ------------------------------------------------------------------ */

/* One full per-CHA snapshot: [socket][cha][slot], raw read-backs. */
typedef uint64_t hbl_cha_snap_t[PLAT_CHA_SAMPLER_MAX_SOCKETS]
                               [PLAT_CHA_SAMPLER_MAX_CHA]
                               [PLAT_CHA_SAMPLER_MAX_EVENTS];

/* What one window looks like on one socket: CHA X's four slots, and the
 * CONTROL group -- every OTHER active CHA of that socket -- as a mean and a
 * standard deviation.  The sd is not decoration: gate G-cha 2 asks whether
 * X's excess over the control is more than five control standard deviations,
 * which is the difference between "the probe is visible on X" and "X happened
 * to be the busy one this window". */
typedef struct {
    uint64_t x[PLAT_CHA_SAMPLER_MAX_EVENTS];
    double   ctl_mean[PLAT_CHA_SAMPLER_MAX_EVENTS];
    double   ctl_sd[PLAT_CHA_SAMPLER_MAX_EVENTS];
    int      nctl;
    int      ok;
} hbl_cha_row_t;

/* 48-bit masked difference, the same rule plat_cha_delta() applies. */
static inline uint64_t hbl_cha_d(uint64_t a, uint64_t b)
{
    return ((b & PLAT_CHA_SAMPLER_CTR_MASK) - (a & PLAT_CHA_SAMPLER_CTR_MASK))
           & PLAT_CHA_SAMPLER_CTR_MASK;
}

/* Difference two per-CHA snapshots on @sock and split them into X and the
 * control group.
 *
 * @ids / @nids is the sampler's ACTIVE LIST, not a count and not 0..n-1: a
 * disabled or absent slice reads its control back as 0 at program time and is
 * skipped, so the survivors need not be contiguous.  Iterating 0..n-1 instead
 * would fold a dead box's zeros into the control mean and leave a live box out
 * of it -- which biases the mean DOWN and the standard deviation UP, i.e. it
 * makes gate G-cha 2 easier to pass, in the direction nobody would notice. */
static void hbl_cha_row(const hbl_cha_snap_t a, const hbl_cha_snap_t b,
                        int sock, int cha_x, const int *ids, int nids,
                        hbl_cha_row_t *out)
{
    memset(out, 0, sizeof *out);
    if (sock < 0 || sock >= PLAT_CHA_SAMPLER_MAX_SOCKETS) return;
    if (!ids || nids <= 0) return;
    double sum[PLAT_CHA_SAMPLER_MAX_EVENTS]  = { 0 };
    double sum2[PLAT_CHA_SAMPLER_MAX_EVENTS] = { 0 };
    int n = 0;
    for (int i = 0; i < nids; i++) {
        const int c = ids[i];
        if (c < 0 || c >= PLAT_CHA_SAMPLER_MAX_CHA) continue;
        if (c == cha_x) {
            for (int e = 0; e < PLAT_CHA_SAMPLER_MAX_EVENTS; e++)
                out->x[e] = hbl_cha_d(a[sock][c][e], b[sock][c][e]);
            continue;
        }
        for (int e = 0; e < PLAT_CHA_SAMPLER_MAX_EVENTS; e++) {
            double d = (double)hbl_cha_d(a[sock][c][e], b[sock][c][e]);
            sum[e] += d; sum2[e] += d * d;
        }
        n++;
    }
    out->nctl = n;
    for (int e = 0; e < PLAT_CHA_SAMPLER_MAX_EVENTS; e++) {
        out->ctl_mean[e] = n ? sum[e] / n : 0.0;
        double var = n > 1 ? (sum2[e] - sum[e] * sum[e] / n) / (n - 1) : 0.0;
        out->ctl_sd[e] = var > 0.0 ? sqrt(var) : 0.0;
    }
    int x_present = 0;
    for (int i = 0; i < nids && !x_present; i++) x_present = (ids[i] == cha_x);
    out->ok = (x_present && n > 0);
}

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
    plat_imc_t   *m2m;            /* home-socket M2M witness, --m2m-set      */
    /* ---- the QUEUE-CHAIN CENSUS (ds 2026-09-04) ---------------------- */
    plat_imc_t   *upi_r;          /* requester-socket M3UPI / UPI handle     */
    plat_imc_t   *upi_h;          /* home-socket handle of the same set      */
    bw_core_pend_t *press;        /* the released pressure cores, --press-set*/
    int           press_ncpu;     /* how many of them actually opened        */
    /* G-clk's reference: the first UPI kfclk rate this run measured, in Hz.
     * 0 until the first `upi_ll` cell sets it (ds s5.2 G-clk). */
    double        upi_kfclk_ref;
    int           burst_k;        /* the k of the window being run, or -1    */
    uint64_t      burst_count;    /* bursts completed in that window         */
    bw_imc_queue_t *rpq;
    bw_vcore_t   *vcore;
    hi_interf_pool_t *ipool;      /* NULL = --interf-group none              */
    uint64_t      i_iters, i_skipped;   /* filled per cell                   */
    double        i_achieved;           /* GiB/s the pool actually delivered */
    plat_cha_sampler_t *tor;
    int           order_index;
    char          run_id[128];
    /* ---- the THREAD LADDER (ds 2026-09-03) ---------------------------- */
    int           rung;          /* pressure threads released this cell     */
    int           top_rung;      /* the largest rung in this run's ladder    */
    uint64_t      stripe_bytes;  /* this rung's per-worker stripe (rev 2)    */
    const bw_buf_t *window;      /* the probe's 1 GiB page                  */
    plat_walk_t   fam;           /* CHA X's family inside it                */
    int           probe_cha;     /* X on the requester socket               */
    int           probe_cha_home;/* X_home on the home socket (= X for P2)  */
    /* The ACTIVE CHA ids per socket -- the control group is "every one of
     * these except X", and the list is not 0..n-1 in general. */
    int           cha_ids[PLAT_CHA_SAMPLER_MAX_SOCKETS][PLAT_CHA_SAMPLER_MAX_CHA];
    int           cha_nids[PLAT_CHA_SAMPLER_MAX_SOCKETS];
    int           cha_tid;       /* FILTER0 tid written, or -1              */
    int           purity_n, purity_ok;
    /* ---- rsf_bwlat (ds 2026-09-05) ------------------------------------ */
    int           cha_y;         /* the diff arm's CHA, -1 otherwise         */
    uint64_t      pool_cha_bytes;/* the --pool-cha pool's size, 0 = no pool  */
    uint64_t      pool_lines;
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
    if (e->rpq) {
        bw_imc_queue_res_t r;
        if (bw_imc_queue_read(e->rpq, &r) == 0) {
            w->rpq_ins = r.rpq_inserts;
            w->rpq_occ = r.rpq_occupancy;
            w->wpq_ins = r.wpq_inserts;
            w->wpq_occ = r.wpq_occupancy;
            w->rpq_ok = 1;
        }
    }
    if (e->vcore && bw_vcore_read(e->vcore, &w->vc) == 0)
        w->vc_ok = 1;
    if (e->m2m) {
        plat_imc_snap_t sn;
        if (plat_imc_snap(e->m2m, &sn) == 0) {
            for (int ev = 0; ev < 4; ev++) {
                uint64_t sum = 0;
                for (int b = 0; b < sn.nbox; b++) sum += sn.c[b][ev];
                w->m2m[ev] = sum;
            }
            w->m2m_ok = 1;
        }
    }
    if (e->upi_r) {
        plat_imc_snap_t sn;
        if (plat_imc_snap(e->upi_r, &sn) == 0) {
            for (int ev = 0; ev < 4; ev++) {
                uint64_t sum = 0;
                for (int b = 0; b < sn.nbox; b++) sum += sn.c[b][ev];
                w->upi_r[ev] = sum;
            }
            w->upi_r_ok = 1;
        }
    }
    if (e->upi_h) {
        plat_imc_snap_t sn;
        if (plat_imc_snap(e->upi_h, &sn) == 0) {
            for (int ev = 0; ev < 4; ev++) {
                uint64_t sum = 0;
                for (int b = 0; b < sn.nbox; b++) sum += sn.c[b][ev];
                w->upi_h[ev] = sum;
            }
            w->upi_h_ok = 1;
        }
    }
    if (e->press) {
        /* bw_core_pend_res_t's four fields ARE slots 0..3 in order
         * (bw_pmon.c: l1d_pending = sum[0] ... stall_l3_miss = sum[3]).  The
         * field NAMES are the fixed table's and describe no other set, which
         * is why they are copied positionally into press_c[] and the CSV
         * names them by position too -- the `press_set` column says how to
         * read them. */
        bw_core_pend_res_t r;
        if (bw_core_pend_read(e->press, &r) == 0) {
            w->press_c[0] = r.l1d_pending;
            w->press_c[1] = r.offc_outstanding;
            w->press_c[2] = r.core_clk;
            w->press_c[3] = r.stall_l3_miss;
            w->press_ok = 1;
        }
    }
}

static void witness_delta(const witness_t *w0, const witness_t *w1,
                          uint64_t *cas_rd, uint64_t *cas_wr,
                          uint64_t *tor_ins, uint64_t *tor_occ)
{
    if (w0->imc_ok && w1->imc_ok) {
        *cas_rd = w1->cas_rd - w0->cas_rd;
        *cas_wr = w1->cas_wr - w0->cas_wr;
    }
    if (w0->tor_ok && w1->tor_ok) {
        *tor_ins = w1->tor_ins[1] - w0->tor_ins[1];
        *tor_occ = w1->tor_occ[1] - w0->tor_occ[1];
    }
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

/* One solo victim pass with a counter bracket: the distribution plus the
 * "victim reached DRAM" per-hop proofs.  Any output pointer may be NULL.
 * elapsed_s (may be NULL) gets the wall time of the pass — per-sample wall
 * rate vs per-hop TSC catches a chase that is not really DRAM-bound.
 * Returns 0 on success (the samples arrived), 1 on a victim timeout. */
static int run_victim_solo(env_t *e, dist_summary_t *d, const char *pass,
                           double *cas_per_hop,
                           double *tor_ins_per_hop, uint64_t *cas_rd,
                           uint64_t *cas_wr, double *elapsed_s, hbl_lvl_t *lv)
{
    cfg_t *cfg = e->cfg;
    int want_witness = (cas_per_hop || tor_ins_per_hop || cas_rd || cas_wr);
    witness_t w0, w1;
    memset(&w0, 0, sizeof(w0));
    memset(&w1, 0, sizeof(w1));
    if (want_witness) witness_read(e, &w0);
    double t0 = now_s();
    victim_launch(&g_victim, cfg->samples);
    while (g_victim.nsamples < (uint64_t)cfg->samples
           && now_s() - t0 < HBL_VICTIM_TIMEOUT_S) sleepf(0.005);
    int ok = g_victim.nsamples >= (uint64_t)cfg->samples;
    if (victim_stop_wait(&g_victim) != 0) {
        fprintf(stderr, "[victim] pass %s did not park within %.0f s -- "
                "treating the pass as failed rather than reading its state "
                "from under it\n", pass, HBL_VICTIM_TIMEOUT_S);
        ok = 0;
    }
    if (elapsed_s) *elapsed_s = now_s() - t0;
    if (want_witness) witness_read(e, &w1);
    victim_dist(&g_victim, d, pass);
    if (cas_per_hop) *cas_per_hop = -1.0;
    if (tor_ins_per_hop) *tor_ins_per_hop = -1.0;
    if (cas_rd) *cas_rd = 0;
    if (cas_wr) *cas_wr = 0;
    if (lv) memset(lv, 0, sizeof(*lv));
    /* Under BW_VCORE_SET_LEVELS the four vcore slots carry the victim
     * thread's retired-load level mix; the struct field names are the
     * OFFCORE set's and do not describe them (bw_pmon.h). */
    if (lv && (cfg->expect_hit || cfg->vcore_levels)
            && w0.vc_ok && w1.vc_ok && d->nsamples) {
        double hops = (double)d->nsamples * (double)cfg->hops;
        lv->l1   = (double)(w1.vc.offc_occ - w0.vc.offc_occ) / hops;
        lv->l2   = (double)(w1.vc.offc_ins - w0.vc.offc_ins) / hops;
        lv->l3   = (double)(w1.vc.clk      - w0.vc.clk)      / hops;
        lv->miss = (double)(w1.vc.l1d_pend - w0.vc.l1d_pend) / hops;
        lv->ok   = 1;
    }
    if (want_witness && d->nsamples) {
        if (w0.imc_ok && w1.imc_ok) {
            uint64_t rd = w1.cas_rd - w0.cas_rd;
            if (cas_rd) *cas_rd = rd;
            if (cas_wr) *cas_wr = w1.cas_wr - w0.cas_wr;
            if (cas_per_hop)
                /* The write victim's proof is the WRITE counter: its timed
                 * op is a CLFLUSH of a dirty line, which makes one DRAM
                 * write and no read.  Reusing the read counter would gate
                 * the write cell on a quantity it cannot produce, and every
                 * cell would read `victim_shallow`. */
                *cas_per_hop = (double)(cfg->vic_wr ? (w1.cas_wr - w0.cas_wr)
                                                    : rd)
                               / ((double)d->nsamples * (double)cfg->hops);
        }
        if (w0.tor_ok && w1.tor_ok && tor_ins_per_hop) {
            *tor_ins_per_hop = (double)(w1.tor_ins[1] - w0.tor_ins[1])
                               / ((double)d->nsamples * (double)cfg->hops);
        }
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

/* Count CSV fields, honouring double quotes.  Three columns of this row carry
 * embedded commas (the two cpu lists and `notes`), so a plain comma count is
 * wrong by however many cores the run uses.
 *
 * WHY THIS IS CHECKED AT RUN TIME AND NOT BY READING THE CODE.  The row is one
 * snprintf of ~90 conversions and the header is a concatenation of string
 * literals; adding a column to one and not the other produces a CSV that
 * every reader parses happily and shifts by one column from that point on.
 * Nothing downstream can see it -- the values are all numbers. */
static int hbl_csv_fields(const char *s)
{
    int n = 1, q = 0;
    for (; *s; s++) {
        if (*s == '"') q = !q;
        else if (*s == ',' && !q) n++;
    }
    return n;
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

/* In target mode every worker is released, so the "rung" is the whole pool.
 * Named rather than inlined so the two ladders read the same at the call
 * site: the rung is a property of the cell in both. */
static int e_unused_rung(const env_t *e) { return e->nworkers; }

/* One rep x target cell: solo_before, pressure co-run window, recovery_after,
 * one result.csv row.  Returns 0 on success, 1 on a hard failure. */
static int run_target_cell(env_t *e, double target, int rep)
{
    cfg_t *cfg = e->cfg;
    int rc = 0;
    char started[64], ended[64];
    utc_now(started, sizeof(started));
    /* THE TWO LADDERS.  In `target` mode the rung is a commanded bandwidth and
     * the workers are paced; in `threads` mode the rung is a THREAD COUNT and
     * nothing is paced (ds 2026-09-03 s0).  Every branch below that mentions
     * pacing is guarded, and the target path is what it always was. */
    const int threads_mode = (cfg->ladder_mode == HBL_LADDER_THREADS);
    int unpaced = threads_mode ? 1 : (target < 0.0);
    int release = threads_mode ? (e->rung > 0) : (target != 0.0);
    /* Per-cell state.  `burst_k` is NOT among it: the sweep loop in main()
     * sets it before every call (-1 on an ordinary run, this window's k on a
     * burst one), so clearing it here would silently turn every burst cell
     * back into the one-line probe -- which is exactly what happened on the
     * first live smoke: seven k values all reported the same 145.5 ns and
     * burst_k came back -1 in every row. */
    e->burst_count = 0;
    e->press       = NULL;
    e->press_ncpu  = 0;

    /* Per-cell raw log opens FIRST so a failed cell is still auditable. */
    char case_name[128];
    char rung_tag[48];
    /* THE BURST k IS PART OF THE CELL'S IDENTITY (ds 2026-09-04 s7.1): one
     * histogram per k, and the file name is what joins it back to the row. */
    g_victim.burst_k = (threads_mode && cfg->probe_burst) ? e->burst_k : 0;
    if (threads_mode && cfg->probe_burst)
        snprintf(rung_tag, sizeof(rung_tag), "n%d.k%d", e->rung, e->burst_k);
    else if (threads_mode) snprintf(rung_tag, sizeof(rung_tag), "n%d", e->rung);
    else snprintf(rung_tag, sizeof(rung_tag), "%s", unpaced ? "unpaced" : "t");
    snprintf(case_name, sizeof(case_name), "cell.%d.%s.rep%d.log",
             e->order_index, rung_tag, rep);
    /* The same identity, in a form that is legal as a file-name stem, for the
     * three passes' sample records.  result.csv's cell/target/rep columns are
     * what join it back to a point on the figure. */
    snprintf(g_cell_tag, sizeof(g_cell_tag), "c%d.%s.rep%d",
             e->order_index, rung_tag, rep);
    FILE *lf = plat_report_raw(e->ctx->rep, case_name);
    fprintf(lf, "cell=%d target=%.1f rep=%d unpaced=%d started=%s "
            "ring_mib=%llu ring_slots=%llu\n",
            e->order_index, target, rep, unpaced, started,
            (unsigned long long)(e->vring->bytes >> 20),
            (unsigned long long)(e->vring->bytes / 8));
    fflush(lf);
    char notes[512];
    notes[0] = '\0';

    /* ---- 1. solo_before ------------------------------------------------ */
    dist_summary_t db, da, dc;
    double solo_cas_hop = -1.0, solo_tor_hop = -1.0;
    double solo_b_elapsed = -1.0, solo_a_elapsed = -1.0;
    uint64_t solo_cas_rd = 0, solo_cas_wr = 0;
    hbl_lvl_t lv;
    memset(&lv, 0, sizeof(lv));
    /* The SOLO pass's own empty bracket.  G-fence compares this cell's solo
     * p50 against the frame the SOLO pass measured, not against whatever the
     * recovery pass later re-measures. */
    uint64_t solo_frame = 0;
    if (run_victim_solo(e, &db, "solo_before", &solo_cas_hop, &solo_tor_hop,
                        &solo_cas_rd, &solo_cas_wr, &solo_b_elapsed,
                        &lv) != 0) {
        fprintf(stderr, "[cell] solo_before victim timed out\n");
        fprintf(lf, "FAILED: solo_before victim timeout\n");
        fflush(lf);
        rc = 1;
        goto out;
    }
    solo_frame = g_victim.frame;

    /* THE DECIMATION FACTOR, from THIS cell's solo pass (ds s3.3).  65 536
     * ordered points must span the whole co-run window, and how many samples
     * that is depends on the kernel and on the rung -- a rd probe at N = 0
     * samples ten times faster than a wb probe at N = 31.  Measured, not
     * assumed: solo_before just ran the same kernel on the same core. */
    if (threads_mode && solo_b_elapsed > 0.0 && db.nsamples > 0) {
        double rate = (double)db.nsamples / solo_b_elapsed;
        double want = rate * cfg->window_s;
        uint32_t k = (uint32_t)(want / (double)HBL_RAW_POINTS);
        g_victim.raw_k = k < 1 ? 1 : k;
    }

    /* ---- 2. warmup: arm the pressure and let it settle ------------------ */
    /* The interferer comes up WITH the pressure, and both are down for the
     * solo passes on either side.  So solo is the un-interfered baseline and
     * the co-run number carries pressure + interference together, which is
     * what the figure's three lines compare. */
    hi_interf_counts_t ic0, ic1;
    double t_i0 = 0.0;
    memset(&ic0, 0, sizeof(ic0));
    memset(&ic1, 0, sizeof(ic1));
    e->i_iters = e->i_skipped = 0;
    e->i_achieved = -1.0;
    if (e->ipool) {
        hi_interf_release(e->ipool, cfg->interf_target);
        sleepf(0.02);                    /* settle before the snapshot */
        hi_interf_snap(e->ipool, &ic0);
        t_i0 = now_s();
    }
    if (threads_mode) {
        /* Cut this rung's stripes BEFORE the release: the workers are parked
         * here (the previous cell parked them, and they start parked). */
        if (g_npool > 0)
            /* rsf_bwlat: the family pool, re-cut per rung (ds s3.5). */
            e->stripe_bytes = hbl_fam_split_workers(e->workers, e->nworkers,
                                                    e->rung, g_pool, g_npool,
                                                    g_pool_m,
                                                    cfg->chunk / HBL_LINE)
                              * HBL_LINE;
        else
        e->stripe_bytes = cfg->stripe_pool
            ? hbl_stripe_pool_split(e->workers, e->nworkers, e->rung,
                                    (const char *)e->pbuf->base,
                                    cfg->ws_per_core_b * (uint64_t)e->nworkers,
                                    cfg->chunk)
            : cfg->ws_per_core_b;
        hbl_release_n(e->ctl, e->workers, e->nworkers, e->rung);
    } else {
        hbl_release(e->ctl, e->nworkers, release ? target : 0.0, cfg->chunk);
    }
    if (release) sleepf(cfg->warmup_s);

    /* ---- 2b. press_only: THE SAME LOAD WITH NO PROBE (ds s3.4) ---------- */
    /* This window is the whole reason CHA X can be read at a loaded rung.
     * X's counters in the co-run window hold the probe AND whatever share of
     * the pressure hashes to X; subtract this window, scaled by the two
     * windows' pressure rates, and what is left is the probe.  It comes
     * FIRST and the pressure is not parked between the two, so the machine
     * the difference is taken across is one continuous state.
     *
     * At N = 0 it is still taken: with nothing running it measures the
     * ambient, which is the number that says whether "the probe's own" is a
     * difference of two large figures or of two small ones. */
    hbl_cha_snap_t po_a, po_b, co_a, co_b;
    memset(po_a, 0, sizeof po_a); memset(po_b, 0, sizeof po_b);
    memset(co_a, 0, sizeof co_a); memset(co_b, 0, sizeof co_b);
    uint64_t po_lines = 0;
    double po_secs = 0.0;
    /* THE PEER (ntw_nail) RUNS FROM HERE TO THE END OF co_run: through the
     * press_only window (peer alone) and the co_run window (probe + peer),
     * and is parked before the recovery pass, so both solo passes are the
     * probe alone.  Its lines are counted inside each window's line-count
     * bracket, like the pressure's. */
    uint64_t peer_lines_po = 0, peer_lines_co = 0;
    double peer_secs_po = 0.0, peer_secs_co = 0.0;
    peer_launch(&g_peer);
    /* ---- the PRESSURE cores' counters (ds 2026-09-04 s3 item 2) ---------
     * Opened HERE, after hbl_release_n() has set `active`, because the set of
     * cores is the rung's and changes every cell.  They are per-cpu fds, so
     * this is N x 4 of them at the top rung and they must all be closed
     * before the next cell opens its own.
     *
     * WHAT IT BUYS.  On the read kernel it is a DIRECT measurement of how
     * long an average pressure request lives -- the thread ladder had only
     * the probe's, and the claim "the probe is an average request" (ds s10
     * item 1) has no other check.  On the NT kernel there is no residency to
     * be had (bw_pmon.h's store set) and what it gives instead is the two
     * blocked-cycle fractions. */
    witness_t wp0, wp1;
    memset(&wp0, 0, sizeof wp0); memset(&wp1, 0, sizeof wp1);
    if (threads_mode && cfg->press_sid >= 0) {
        /* One entry per PAIR is the ceiling on workers (bw_alloc gives one
         * pressure thread per pair minus the victim's), so HBL_MAX_PAIRS
         * bounds this list without reaching for bw_pmon.c's private cap. */
        int cpus[HBL_MAX_PAIRS];
        int n = 0;
        for (int i = 0; i < e->nworkers && n < HBL_MAX_PAIRS; i++)
            if (e->workers[i].active) cpus[n++] = e->workers[i].cpu;
        if (n > 0) {
            e->press = bw_core_pend_open_set(cpus, n, cfg->press_sid);
            if (!e->press) {
                note(notes, sizeof(notes), "press_set_unavailable;");
                e->press_ncpu = 0;
            } else {
                bw_core_pend_res_t r;
                e->press_ncpu = bw_core_pend_read(e->press, &r) == 0
                                ? r.ncpus : 0;
            }
        } else {
            /* N = 0: no core released, so there is nothing to open.  The
             * columns are EMPTY, which is the honest answer -- a zero would
             * read as "the pressure cores stalled not at all". */
            e->press_ncpu = 0;
        }
    }
    if (threads_mode) {
        /* Same bracket shape as the co_run window below, in the same order:
         * per-CHA snapshot, line count, the window, line count, per-CHA
         * snapshot.  The scaling that joins them is only valid if the two
         * brackets cover the same thing. */
        /* THE PRESSURE-CORE READ GOES OUTSIDE BOTH BRACKETS, exactly as the
         * co-run window's witness_read() does and for the reason stated
         * there: reading N x 4 per-cpu fds takes tens of microseconds, and an
         * interval inside the per-CHA bracket but outside the line-count
         * bracket adds pressure traffic that the delivered-line scaling
         * cannot cancel. */
        if (e->press) witness_read(e, &wp0);
        plat_cha_sampler_read_now_percha(e->tor, po_a);
        double p0 = now_s();
        uint64_t pl0 = hbl_lines_sum(e->workers, e->nworkers);
        uint64_t pe0 = g_peer.lines;
        sleepf(cfg->window_s);
        uint64_t pl1 = hbl_lines_sum(e->workers, e->nworkers);
        uint64_t pe1 = g_peer.lines;
        po_secs = now_s() - p0;
        peer_lines_po = pe1 - pe0;
        peer_secs_po  = po_secs;
        plat_cha_sampler_read_now_percha(e->tor, po_b);
        if (e->press) witness_read(e, &wp1);   /* outside both brackets */
        po_lines = pl1 - pl0;
    }

    /* ---- 3. co-run window ----------------------------------------------- */
    witness_t w0, w1;
    witness_read(e, &w0);
    /* THE PER-CHA BRACKET MUST MATCH THE LINE-COUNT BRACKET, on both windows.
     * The X difference subtracts press_only's counts scaled by the ratio of
     * DELIVERED LINES, so any interval that is inside one bracket and outside
     * the other adds pressure traffic the scaling cannot cancel.  The two
     * witness_read() calls are ~1 ms of preads each; leaving them inside the
     * per-CHA bracket and outside the line count put ~2 ms of one window's
     * pressure into the probe's own residency at every loaded rung. */
    if (threads_mode) plat_cha_sampler_read_now_percha(e->tor, co_a);
    double t0 = now_s();
    uint64_t seed0 = hbl_seed_sum(e->workers, e->nworkers);
    uint64_t lines0 = hbl_lines_sum(e->workers, e->nworkers);
    uint64_t peer_c0 = g_peer.lines;
    /* THE BURST BUDGET IS ARMED FOR THIS WINDOW ONLY (ds s9 item 19).  The
     * solo passes above and the recovery pass below leave it at 0, because
     * they need cfg.samples to complete and their wraps do not touch the
     * measurement -- the burst curve is the CO-RUN p50. */
    g_victim.burst_cap = (threads_mode && cfg->probe_burst && e->burst_k > 0)
        ? hbl_burst_plan(1ULL << e->fam.m, e->burst_k, 0.0, NULL) : 0;
    victim_launch(&g_victim, cfg->samples);
    double bins[HBL_MAX_BINS];
    int nbins = 0;
    uint64_t lines_prev = lines0;
    while (now_s() - t0 < cfg->window_s) {
        sleepf(HBL_BIN_S);
        uint64_t lnow = hbl_lines_sum(e->workers, e->nworkers);
        double bw = (double)(lnow - lines_prev) * (double)HBL_LINE
                    / HBL_BIN_S / (double)(1ULL << 30);
        if (nbins < HBL_MAX_BINS) bins[nbins++] = bw;
        lines_prev = lnow;
    }
    int co_parked = victim_stop_wait(&g_victim);
    g_victim.burst_cap = 0;       /* the recovery pass is uncapped again */
    double t1 = now_s();
    uint64_t lines1 = hbl_lines_sum(e->workers, e->nworkers);
    uint64_t peer_c1 = g_peer.lines;
    uint64_t seed1 = hbl_seed_sum(e->workers, e->nworkers);
    if (threads_mode) plat_cha_sampler_read_now_percha(e->tor, co_b);
    witness_read(e, &w1);
    peer_lines_co = peer_c1 - peer_c0;
    peer_secs_co  = t1 - t0;
    /* Park the peer HERE, before the recovery pass, so the pass after this
     * window is the probe alone again (the solo passes are its baseline). */
    if (peer_park(&g_peer) != 0)
        note(notes, sizeof(notes), "peer_stop_timeout;");
    if (co_parked != 0)
        note(notes, sizeof(notes), "probe_stop_timeout;");
    victim_dist(&g_victim, &dc, "co_run");
    /* Park the interferer here, before the recovery pass, and meter it over
     * its OWN interval -- it also runs through the warmup, so dividing by the
     * sampled window would overstate the delivered rate.  The achieved figure
     * is the witness that the commanded GiB/s actually landed: a pool that
     * quietly under-delivers otherwise reads as "interference did nothing". */
    if (e->ipool) {
        double t_i1 = now_s();
        hi_interf_snap(e->ipool, &ic1);
        hi_interf_park(e->ipool);
        e->i_iters   = ic1.iters   - ic0.iters;
        e->i_skipped = ic1.skipped - ic0.skipped;
        if (t_i1 > t_i0)
            e->i_achieved = (double)e->i_iters * (double)HBL_LINE
                            / (t_i1 - t_i0) / (double)(1ULL << 30);
    }

    double achieved = (double)(lines1 - lines0) * (double)HBL_LINE
                      / (t1 - t0) / (double)(1ULL << 30);
    /* THE X AXIS OF THE THREAD LADDER is everything the socket delivered,
     * probe included (ds s2 `achieved_total`).  The probe is serialized -- one
     * line per round trip -- so its share is small, but it is a real thread of
     * the same stream and leaving it out would put the curve slightly to the
     * left of the load that produced it.  The two halves stay in their own
     * columns so a reader can check how small "small" was. */
    double probe_gib_s = 0.0, achieved_total = achieved;
    uint64_t probe_lines = 0, probe_hist_over = 0, probe_frame = 0;
    uint64_t burst_wraps = 0;
    uint32_t probe_raw_k = 0, probe_raw_n = 0;
    if (threads_mode) {
        /* SNAPSHOT THE PROBE'S OWN FIGURES HERE.  The recovery pass below
         * re-launches the probe, and victim_launch() zeroes the histogram,
         * the ordered vector and the delivered-line count and re-measures the
         * frame.  Reading any of them after that point reports the RECOVERY
         * pass -- an unloaded pass -- in columns whose names say co_run. */
        probe_lines     = g_victim.lines;
        probe_hist_over = g_victim.hist_over;
        probe_frame     = g_victim.frame;
        probe_raw_k     = g_victim.raw_k;
        probe_raw_n     = g_victim.raw_n;
        /* Same reason as the five above: the recovery pass re-launches the
         * probe and victim_launch() zeroes both of these. */
        e->burst_count  = g_victim.bursts;
        burst_wraps     = g_victim.burst_wraps;
        if (t1 > t0)
            probe_gib_s = (double)probe_lines * (double)HBL_LINE
                          / (t1 - t0) / (double)(1ULL << 30);
        achieved_total = achieved + probe_gib_s;
    }
    /* THE FIRST BIN IS THE RAMP'S ACCOUNTING TRANSIENT, NOT THE PRESSURE
     * (rsf_bwlat phase 1, 2026-09-05): in 130 cells the only complaint was
     * cov 0.037-0.041, and in every one of them bin 0 alone was high
     * (1.01-1.20x the rest) while bins 1..19 were flat to 0.3 % -- the bytes
     * completed across the window's opening edge land in the first bin.
     * The steadiness that matters for x is bins 1..N-1; bin 0 is still in
     * the mean and still printed in bins_gib_s. */
    double bin_mean = mean_of(bins, nbins);
    double bin_sd = nbins > 2 ? stdev_of(bins + 1, nbins - 1) : stdev_of(bins, nbins);
    double bin_mean_tail = nbins > 2 ? mean_of(bins + 1, nbins - 1) : bin_mean;
    double cov = (nbins > 1 && bin_mean_tail > 0.5) ? bin_sd / bin_mean_tail : 0.0;

    uint64_t w_cas_rd = 0, w_cas_wr = 0, w_tor_ins = 0, w_tor_occ = 0;
    witness_delta(&w0, &w1, &w_cas_rd, &w_cas_wr, &w_tor_ins, &w_tor_occ);
    /* Decomposition witnesses (schema v2): CHA slots 2/3 on the CPU socket,
     * the mem-socket iMC RPQ pair, the victim-core offcore pair. */
    uint64_t w_ev2 = 0, w_ev3 = 0;
    if (w0.tor_ok && w1.tor_ok) {
        w_ev2 = w1.cha_ev2[1] - w0.cha_ev2[1];
        w_ev3 = w1.cha_ev3[1] - w0.cha_ev3[1];
    }
    /* The HOME socket's copy of the same four CHA slots (E2).  On a
     * cross-socket row the requester's CHA and the home's CHA are on
     * DIFFERENT sockets, and the four columns above only ever carried
     * socket 1.  `--cha-group torq_remote` puts TOR_OCCUPANCY/INSERTS.RRQ
     * in slots 0/1, which on the home socket is the remote read's residency
     * -- the segment the Path 4 queue bar needs and IA/IRQ cannot see. */
    uint64_t w_ev2_h = 0, w_ev3_h = 0, w_tor_ins_h = 0, w_tor_occ_h = 0;
    if (w0.tor_ok && w1.tor_ok) {
        int hs = cfg->home_socket; /* the HOME socket, resolved in main() */
        if (hs < 0 || hs >= PLAT_CHA_SAMPLER_MAX_SOCKETS) hs = 0;
        w_tor_ins_h = w1.tor_ins[hs] - w0.tor_ins[hs];
        w_tor_occ_h = w1.tor_occ[hs] - w0.tor_occ[hs];
        w_ev2_h     = w1.cha_ev2[hs] - w0.cha_ev2[hs];
        w_ev3_h     = w1.cha_ev3[hs] - w0.cha_ev3[hs];
    }
    uint64_t w_m2m[4] = { 0, 0, 0, 0 };
    if (w0.m2m_ok && w1.m2m_ok)
        for (int ev = 0; ev < 4; ev++) w_m2m[ev] = w1.m2m[ev] - w0.m2m[ev];
    uint64_t w_rpq_ins = 0, w_rpq_occ = 0, w_wpq_ins = 0, w_wpq_occ = 0;
    if (w0.rpq_ok && w1.rpq_ok) {
        w_rpq_ins = w1.rpq_ins - w0.rpq_ins;
        w_rpq_occ = w1.rpq_occ - w0.rpq_occ;
        w_wpq_ins = w1.wpq_ins - w0.wpq_ins;
        w_wpq_occ = w1.wpq_occ - w0.wpq_occ;
    }
    uint64_t w_vc_clk = 0, w_vc_occ = 0, w_vc_ins = 0, w_vc_l1d = 0;
    /* The CO-RUN level mix, under --expect hit.  The solo mix (lv, above)
     * describes the un-interfered baseline and is what the gate reads; this
     * one describes the window the figure actually plots.  They differ
     * exactly when a third party is invalidating the victim's lines -- with
     * --interf-group ring_wr the solo mix still reads 0 misses/hop while the
     * co-run p50 more than doubles, and the question "what level serves the
     * refill" can only be answered here. */
    hbl_lvl_t colv;
    memset(&colv, 0, sizeof(colv));
    if ((cfg->expect_hit || cfg->vcore_levels)
            && w0.vc_ok && w1.vc_ok && dc.nsamples) {
        double hops = (double)dc.nsamples * (double)cfg->hops;
        colv.l1   = (double)(w1.vc.offc_occ - w0.vc.offc_occ) / hops;
        colv.l2   = (double)(w1.vc.offc_ins - w0.vc.offc_ins) / hops;
        colv.l3   = (double)(w1.vc.clk      - w0.vc.clk)      / hops;
        colv.miss = (double)(w1.vc.l1d_pend - w0.vc.l1d_pend) / hops;
        colv.ok   = 1;
    }
    if (w0.vc_ok && w1.vc_ok) {
        w_vc_clk = w1.vc.clk      - w0.vc.clk;
        w_vc_occ = w1.vc.offc_occ - w0.vc.offc_occ;
        w_vc_ins = w1.vc.offc_ins - w0.vc.offc_ins;
        w_vc_l1d = w1.vc.l1d_pend - w0.vc.l1d_pend;
    }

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
    if (run_victim_solo(e, &da, "recovery", NULL, NULL, NULL, NULL,
                        &solo_a_elapsed, NULL) != 0) {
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
    /* NO PACING GATES IN THREADS MODE (ds s5.2 G-press).  There is no target,
     * so `pacing_error`, `over_delivery` and `saturated_target` have nothing
     * to compare against; what replaces them is the thread count itself,
     * which the CSV records per cell. */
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
    if (e->cfg->expect_hit) {
        /* Inverted gate.  A hit run is valid when the victim's own retired
         * loads did NOT reach memory; the level mix also names the level
         * that served them, which is the axis the figure is drawn against.
         * cas/hop is deliberately unused here -- see HBL_HIT_MISS_HOP. */
        if (!lv.ok) {
            valid = 0;
            note(notes, sizeof(notes), "no_level_witness;");
        } else if (lv.miss > HBL_HIT_MISS_HOP) {
            valid = 0;
            snprintf(nb, sizeof(nb), "victim_deep l3_miss/hop=%.3f;", lv.miss);
            note(notes, sizeof(notes), "%s", nb);
        } else {
            snprintf(nb, sizeof(nb),
                     "hit_levels l1=%.3f l2=%.3f l3=%.3f miss=%.3f;",
                     lv.l1, lv.l2, lv.l3, lv.miss);
            note(notes, sizeof(notes), "%s", nb);
        }
    } else if (threads_mode) {
        /* G-shallow, the thread ladder's form (ds 2026-09-03 s5.2): ONE
         * memory operation per probe line, measured on the SOLO pass where
         * the probe is the only tenant.  The bar is 0.9, not the paced
         * ladder's 0.30 -- a chase over a 256 MiB ring legitimately reads
         * ~0.7 CAS per hop because some hops hit; a probe walking 32 MiB
         * against one slice plus an L2 has no such excuse.
         *
         * The READ kernel's witness is the probe THREAD's own retired-load
         * level mix and not the socket's CAS count: the iMC counter is
         * socket-wide and cannot attribute a miss to one core.  The two
         * write kernels have no per-thread event for a store that never
         * comes back, so they keep the CAS witness -- which is sound HERE
         * because the solo pass has nothing else on the socket. */
        if (cfg->vop == HBL_VOP_RD && !cfg->vcore_levels) {
            /* THE QUEUE-CHAIN CENSUS TAKES THE READ PROBE'S vcore SET AWAY
             * (ds 2026-09-04 s5.1 row 1): it needs the offcore residency
             * pair, and the level mix and the offcore pair cannot share four
             * counters.  Without the level mix `lv.ok` is 0 and the gate
             * below would fail EVERY cell of a read ladder with
             * no_level_witness -- a validity gate turned into a set switch.
             *
             * SO THE READ PROBE'S REACH IS RECORDED HERE AND NOT GATED, and
             * that is a real loss the census pays for the offcore pair.  The
             * obvious substitute -- the solo pass's CAS ratio, which the
             * PACED ladder does gate on -- is not available for the same
             * measured reason the two write kernels stopped using it: the
             * solo pass is ~1.4 ms, the iMC CAS counters are multiplexed
             * (two plat_imc_t handles, six events, four counters), and over a
             * millisecond the rotation may barely sample the event at all.
             * For identical work it has read 0.147, 0.184, 0.481, 0.559 and
             * 2.302.  Gating a read run on that would reject good cells at
             * random and is how 75 of 1443 cells were lost on 2026-09-03.
             *
             * What is left is the CO-RUN window's read CAS, which G-cas
             * records but deliberately does not gate either -- it is
             * socket-wide, so at a low rung it describes the PRESSURE's LLC
             * hits and not the probe's reach.  Both numbers go in the note so
             * a reader can see what the run did have; neither invalidates.
             * ds section 10 carries this as a blind spot of the `rd` half of
             * the census. */
            if (solo_cas_hop < 0.0)
                note(notes, sizeof(notes),
                     "probe_reach_unwitnessed (offcore set: no level mix, "
                     "no solo CAS);");
            else {
                snprintf(nb, sizeof(nb),
                         "probe_cas_rd_per_line=%.3f (offcore set: recorded, "
                         "NOT gated -- a 1.4 ms solo pass on multiplexed iMC "
                         "counters);", solo_cas_hop);
                note(notes, sizeof(notes), "%s", nb);
            }
        } else if (cfg->vop == HBL_VOP_RD && cfg->mem_hdm) {
            /* rsf_bwlat (measured 2026-09-05, phase 0 run 1): on HDM the
             * retired-load L3_MISS event counts 0.33 per line while the
             * probe's TOR inserts on X count 1.0 per line -- the loads reach
             * the CHA, the core event just does not book a CXL-memory load
             * as an L3 miss.  Recorded here; the probe's reach on HDM is
             * judged in the tor_drd run (IA_MISS_DRD inserts per line). */
            snprintf(nb, sizeof(nb), "probe_l3_miss_per_line=%.3f (hdm: "
                     "recorded, not gated);", lv.ok ? lv.miss : -1.0);
            note(notes, sizeof(notes), "%s", nb);
        } else if (cfg->vop == HBL_VOP_RD) {
            if (!lv.ok) {
                valid = 0;
                note(notes, sizeof(notes), "no_level_witness;");
            } else if (lv.miss < 0.9) {
                valid = 0;
                snprintf(nb, sizeof(nb), "probe_shallow l3_miss/line=%.3f;",
                         lv.miss);
                note(notes, sizeof(notes), "%s", nb);
            } else {
                snprintf(nb, sizeof(nb), "probe_l3_miss_per_line=%.3f;",
                         lv.miss);
                note(notes, sizeof(notes), "%s", nb);
            }
        } else {
            /* THE WRITE KERNELS' SOLO-PASS CAS RATIO IS NOISE, and gating on
             * it cost 75 of 1443 cells on 2026-09-03 before this was
             * understood.  The solo pass is ~1.5 ms (16 000 samples at ~93
             * ns); the iMC CAS counters on this box are MULTIPLEXED -- two
             * plat_imc_t handles put six events on four counters, so the
             * kernel rotates them and the read is a scaled estimate -- and
             * over a millisecond the rotation may barely sample the write
             * event at all.  Measured, for identical work: 0.147, 0.184,
             * 0.481, 0.559 ... and 2.302.  A witness that ranges 0.15 to 2.3
             * on the same operation is not a witness.
             *
             * THE CO-RUN WINDOW ANSWERS THE SAME QUESTION AND IS SOUND: over
             * 2 s, G-cas below reads cas_wr/op = 1.006-1.056 on every one of
             * those cells, and it IS gated.  So this is recorded and the
             * writeback's reach is decided there. */
            if (solo_cas_hop < 0.0)
                note(notes, sizeof(notes), "no_solo_cas_witness;");
            else {
                snprintf(nb, sizeof(nb), "probe_cas_wr_per_line=%.3f "
                         "(solo window, recorded not gated);", solo_cas_hop);
                note(notes, sizeof(notes), "%s", nb);
            }
        }
    } else if (solo_cas_hop >= 0.0) {
        if (solo_cas_hop < HBL_SHALLOW_HOP) {
            valid = 0;
            snprintf(nb, sizeof(nb), "victim_shallow cas_%s/hop=%.2f;",
                     cfg->vic_wr ? "wr" : "rd", solo_cas_hop);
            note(notes, sizeof(notes), "%s", nb);
        } else {
            snprintf(nb, sizeof(nb), "solo_cas_%s_per_hop=%.2f;",
                     cfg->vic_wr ? "wr" : "rd", solo_cas_hop);
            note(notes, sizeof(notes), "%s", nb);
        }
    } else if (solo_tor_hop >= 0.0) {
        if (solo_tor_hop < HBL_SHALLOW_HOP) {
            valid = 0;
            snprintf(nb, sizeof(nb), "victim_shallow tor/hop=%.2f;",
                     solo_tor_hop);
            note(notes, sizeof(notes), "%s", nb);
        } else {
            snprintf(nb, sizeof(nb), "solo_tor_per_hop=%.2f;", solo_tor_hop);
            note(notes, sizeof(notes), "%s", nb);
        }
    } else {
        note(notes, sizeof(notes), "no_victim_witness;");
    }
    snprintf(nb, sizeof(nb), "win=%.2fs;bins=%d;bin_mean=%.1f;", t1 - t0,
             nbins, bin_mean);
    note(notes, sizeof(notes), "%s", nb);

    /* ---- 5b. THE THREAD LADDER's own gates (ds 2026-09-03 s5.2) --------- */
    /* Slot discipline for every group this ladder runs: slot 0 is the
     * occupancy-like counter and slot 1 its inserts.  So slot 1 IS the count
     * of requests, on X and on the control alike. */
    enum { HBL_SLOT_OCC = 0, HBL_SLOT_INS = 1 };
    hbl_cha_row_t xr_co, xr_po, xhr_co, xhr_po;
    memset(&xr_co, 0, sizeof xr_co); memset(&xr_po, 0, sizeof xr_po);
    memset(&xhr_co, 0, sizeof xhr_co); memset(&xhr_po, 0, sizeof xhr_po);
    double x_ins_frac = -1.0, own_ins_frac = -1.0;
    double press_scale = 0.0;
    if (threads_mode) {
        const int rsock = cfg->host_socket;
        const int hsock = (cfg->home_socket >= 0 &&
                           cfg->home_socket < PLAT_CHA_SAMPLER_MAX_SOCKETS)
                          ? cfg->home_socket : 0;
        const int *rid = e->cha_ids[rsock], rn = e->cha_nids[rsock];
        const int *hid = e->cha_ids[hsock], hn = e->cha_nids[hsock];
        hbl_cha_row(co_a, co_b, rsock, e->probe_cha,      rid, rn, &xr_co);
        hbl_cha_row(po_a, po_b, rsock, e->probe_cha,      rid, rn, &xr_po);
        hbl_cha_row(co_a, co_b, hsock, e->probe_cha_home, hid, hn, &xhr_co);
        hbl_cha_row(po_a, po_b, hsock, e->probe_cha_home, hid, hn, &xhr_po);

        /* HOW MANY iA TOR ENTRIES ONE TIMED SAMPLE MAKES ON CHA X.
         *
         * ONE for `rd` (a DRd) and for `nt` (a WCiLF).  TWO for `wb`: the
         * sub-batch seed is an ordinary store to a line the core does not
         * own, which is an RFO read, and the timed CLFLUSH is the second.
         * The seed is deliberately untimed but it is NOT invisible -- it
         * lands on the same slice, in the same window, from the same core.
         * A gate that expected one insert per sample would mark every single
         * wb cell invalid, and the reason would look like the CHA-X
         * construction failing rather than like the kernel being what the ds
         * says it is (its section 10 blind spot 9). */
        /* HOW MANY REQUESTS ONE TIMED SAMPLE MAKES ON CHA X -- and why the
         * gate counts them in the CLASS window and nowhere else.
         *
         * MEASURED, phase 0 of 2026-09-03, tid-filtered on the probe core:
         *   kernel   aggregate iA / sample      its own class / sample
         *   rd       2.04 parked -> 1.12 loaded        1.004 / 1.018
         *   nt       1.04           1.19               (aggregate == class)
         *   wb       2.04           2.04               1.00
         * The aggregate is not a constant and for `rd` it is not even
         * monotone in load.  Two mechanisms, both real:
         *   - `wb` issues TWO iA requests per timed sample, the untimed
         *     seed's RFO and the timed CLFLUSH;
         *   - `rd` issues one demand read plus, when the core evicts the
         *     line itself, a clean-eviction notification.  Under load the
         *     pressure's fills take the SF entry first and the CHA
         *     back-invalidates instead, which is CHA-initiated and not an iA
         *     request -- so that second insert fades from ~1.0 to ~0.1.
         *
         * THE CLASS WINDOW HAS NO SUCH PROBLEM: it counts the probe's own
         * timed opcode, exactly once per sample, at every rung and for every
         * kernel.  So that is where G-cha 2 and G-cha 3 are decided, and the
         * aggregate difference is recorded beside them without gating.
         *
         * IT ALSO MATTERS FOR THE ANSWER, not only for the gate: the
         * aggregate X difference for `rd` is a blend of the read's residency
         * and the clean eviction's, in a mix that changes with load.  The
         * reducer therefore takes `x_res` from the class run. */
        const int is_class = (cfg->cha_gid == BW_PMON_TOR_DRD ||
                              cfg->cha_gid == BW_PMON_TOR_CLFLUSH ||
                              cfg->cha_gid == BW_PMON_TOR_WCILF);
        /* tor_rfo counts the wb kernel's SEED, which is also exactly one per
         * timed sample -- it is a class window too, just not the timed one. */
        const int is_seed_class = (cfg->cha_gid == BW_PMON_TOR_RFO);
        const double ins_per_sample = 1.0;

        /* WHICH GROUPS CAN BE GATED ON THAT AT ALL.  Slot 1 is "this group's
         * insert count", and only the iA-side groups count the probe's own
         * requests there:
         *   occ           TOR_INSERTS.IA          -- the aggregate, gateable
         *   tor_own       the same under the tid  -- gateable
         *   ingress       RxC_INSERTS.IRQ         -- NOT gateable: a bounced
         *                 request re-inserts, and under load the sfb work
         *                 measured ~8 rejects per insert, so the count is a
         *                 pipeline-pass count and not a request count
         *   irq_own       ditto, tid'd
         *   the class groups (tor_drd / tor_clflush / tor_wcilf) count ONE
         *                 opcode class, so for wb they see 1 of the 2
         *   torq_remote / torq_wbq   RRQ / WBQ inserts, which on the
         *                 REQUESTER socket are ~0 -- those groups' subject is
         *                 the HOME side and X_home
         * So the construction is certified on the `occ` and `tor_own` runs,
         * and every other run RECORDS x_ins_frac without gating on it.  A
         * campaign whose occ run passed and whose ingress run "failed" would
         * be throwing away good cells for a counter that never claimed to
         * count requests. */
        /* The kernel's OWN class is the one that counts the timed request.
         * tor_rfo counts the seed instead, which is one per sample too but is
         * not the request being timed -- recorded, not gated. */
        const int own_class = (cfg->vop == HBL_VOP_RD
                                   ? (cfg->cha_gid == BW_PMON_TOR_DRD)
                               : cfg->vop == HBL_VOP_NT
                                   ? (cfg->cha_gid == BW_PMON_TOR_WCILF)
                                   : (cfg->cha_gid == BW_PMON_TOR_CLFLUSH));
        const int gate_x = own_class;
        /* G-own is a CROSS-CHECK between two algorithms (ds section 6 item 4),
         * not a validity gate, and it cannot be one: the tid pair can only be
         * the AGGREGATE -- an occupancy event is counter-0-only, so a group
         * cannot carry both a tid and a class occupancy -- and the aggregate
         * is the load-dependent quantity above.  It is recorded at every rung
         * and compared in the results document. */
        const int gate_own = 0;
        (void)is_class; (void)is_seed_class;

        /* s: the two windows' PRESSURE rates.  The press_only and co_run
         * windows are the same length but not the same load -- the probe
         * takes a little bandwidth from the pressure -- so X's press_only
         * count is scaled by the delivered-line ratio before subtracting.
         * At N = 0 there is no pressure and s is 0, which turns the
         * difference into the plain count (G-cha 2's form). */
        press_scale = po_lines ? (double)(lines1 - lines0) / (double)po_lines
                               : 0.0;
        const double nsamp = (double)dc.nsamples;

        /* G-cha 3 -- can the difference still COUNT the probe under load?
         * Reported as a MULTIPLE OF THE EXPECTED inserts per sample, so the
         * number means the same thing for all three kernels. */
        if (nsamp > 0 && xr_co.ok) {
            double d = (double)xr_co.x[HBL_SLOT_INS]
                     - (double)xr_po.x[HBL_SLOT_INS] * press_scale;
            x_ins_frac = d / (nsamp * ins_per_sample);
            /* G-cha 3 IS RECORDED, NOT GATED, AND PHASE 0 IS WHY.
             *
             * At 125 GiB/s the probe's own 32 MiB working set evicts the
             * PRESSURE's lines from slice X, so the pressure misses about 1 %
             * more with the probe beside it than without.  The probe is only
             * ~3 % of X's traffic there, so a 1 % perturbation of the other
             * 97 % is a 33 % error on the probe's share -- measured
             * 2026-09-03: class inserts 135.9 M co-run against 130.5 M
             * press-only, difference 5.28 M against 3.98 M samples, x_ins_frac
             * 1.33.  Scaling by delivered lines cannot cancel that: the
             * pressure delivered the SAME number of lines (s = 1.0007), it
             * just paid more misses for them.
             *
             * This is the resolution of the differencing instrument at that
             * load, not a fault in the cell -- the ds's own blind spot 4 says
             * so and names the tid filter as the authority when the two
             * disagree (section 6 item 4).  The tid filter measures the same
             * quantity at 1.004 parked and 1.018 loaded.  So the number is
             * recorded at every rung, both algorithms are in the CSV, and the
             * cell's validity rests on the gates that CAN decide it: purity
             * (G-cha 1), the parked rung (G-cha 2), and the per-op witnesses. */
            if (gate_x && e->rung == 0
                    && (x_ins_frac < 0.85 || x_ins_frac > 1.15)) {
                valid = 0;
                snprintf(nb, sizeof(nb), "g_cha3 x_ins_frac=%.3f;",
                         x_ins_frac);
                note(notes, sizeof(notes), "%s", nb);
            } else {
                snprintf(nb, sizeof(nb), "x_ins_frac=%.3f%s;", x_ins_frac,
                         (gate_x && e->rung == 0) ? ""
                                                  : " (recorded, not gated)");
                note(notes, sizeof(notes), "%s", nb);
            }
        } else if (nsamp > 0 && gate_x && e->rung == 0) {
            valid = 0;
            note(notes, sizeof(notes), "g_cha2 no_percha;");
        }

        /* G-cha 2 -- at the parked rung X must stand out of the control by
         * more than five control standard deviations.  Only at N = 0: under
         * load the pressure's own share of X swamps the excess, which is
         * exactly why G-cha 3 exists. */
        if (gate_x && e->rung == 0 && nsamp > 0 && xr_co.ok) {
            double ex = (double)xr_co.x[HBL_SLOT_INS]
                      - xr_co.ctl_mean[HBL_SLOT_INS];
            double sd = xr_co.ctl_sd[HBL_SLOT_INS];
            double frac = ex / (nsamp * ins_per_sample);
            /* A control group with ZERO spread is the STRONGEST result this
             * gate can get, not a failure: every other slice read exactly the
             * same count and X stands alone.  Dividing by it would give 0 and
             * reject the cleanest cell of the campaign. */
            double z = sd > 0.0 ? ex / sd : (ex > 0.0 ? 1e9 : 0.0);
            snprintf(nb, sizeof(nb), "g_cha2 frac=%.3f z=%s;", frac,
                     sd > 0.0 ? "" : "inf(sd=0)");
            note(notes, sizeof(notes), "%s", nb);
            if (sd > 0.0) {
                snprintf(nb, sizeof(nb), "z=%.1f;", z);
                note(notes, sizeof(notes), "%s", nb);
            }
            if (frac < 0.9 || frac > 1.1 || z < 5.0) {
                valid = 0;
                note(notes, sizeof(notes), "g_cha2_fail;");
            }
        }

        /* G-own -- the tid filter's independent count of the same thing.
         * Only meaningful in a run that programmed a tid; the socket sum is
         * the probe's own traffic there, because the filter already removed
         * everyone else. */
        if (e->cha_tid >= 0 && nsamp > 0 && w0.tor_ok && w1.tor_ok) {
            own_ins_frac = (double)w_tor_ins / (nsamp * ins_per_sample);
            snprintf(nb, sizeof(nb), "g_own frac=%.3f%s;", own_ins_frac,
                     gate_own ? "" : " (recorded, not gated)");
            note(notes, sizeof(notes), "%s", nb);
            if (gate_own && (own_ins_frac < 0.9 || own_ins_frac > 1.1)) {
                valid = 0;
                note(notes, sizeof(notes), "g_own_fail;");
            }
        }

        /* G-fence -- did the fence actually WAIT for this line?  A probe
         * whose p50 is the empty bracket is measuring the timer, and for the
         * NT kernel whether MFENCE waits for the global observation of a
         * streaming store is an open question the ds refuses to assume
         * (s11 item 5).  Checked on the SOLO pass, where there is nothing
         * else to hide behind. */
        if (cfg->vop == HBL_VOP_NT) {
            double frame_ns = (double)host_tsc_to_ns(solo_frame);
            snprintf(nb, sizeof(nb), "g_fence solo_p50=%.1f frame=%.1f;",
                     db.p50, frame_ns);
            note(notes, sizeof(notes), "%s", nb);
            /* FOUR times the empty bracket, not five.  Phase 0 measured a
             * 31 ns MFENCE frame against a 145 ns solo p50 -- a ratio of 4.7,
             * which the ds's 5.0 would have rejected while the fence is
             * demonstrably on the path: the same p50 rises to ~950 ns at 31
             * threads.  4.0 keeps the gate's job (catch a fence that returns
             * at the timer floor) and stops it rejecting a fence that works. */
            if (!(db.p50 >= 4.0 * frame_ns && frame_ns > 0.0)) {
                valid = 0;
                note(notes, sizeof(notes), "g_fence_fail;");
            }
        }

        /* G-burst, first condition (ds 2026-09-04 s5.2).  ONE burst must be
         * exactly k requests leaving the core.  Fewer means two of the k
         * lines merged in one write-combining buffer -- and then the burst
         * held fewer than k buffers, so the knee is at the wrong k and the
         * whole fit is wrong.  More means the core re-issued.
         *
         * The witness is OFFCORE_REQUESTS.ALL_REQUESTS in slot 0 of the
         * `store` vcore set; a burst run without that set cannot judge this
         * and says so rather than passing silently.  The monotonicity and
         * knee-position halves of G-burst are the reducer's -- they compare
         * cells and this code sees one. */
        if (cfg->probe_burst && e->burst_count > 0) {
            if (strcmp(vcore_set_name(cfg), "store") != 0) {
                note(notes, sizeof(notes), "g_burst_no_witness;");
            } else if (w0.vc_ok && w1.vc_ok) {
                double per = (double)w_vc_occ / (double)e->burst_count;
                /* RECORDED, NOT GATED -- and the first live runs are why.
                 * ds s5.2 writes G-burst's first condition as "k +/- 10 %,
                 * and a cell that fails it is void", on the assumption that
                 * OFFCORE_REQUESTS.ALL_REQUESTS is a clean per-line count of
                 * what the probe issued.  It is neither, for two reasons
                 * measured on 2026-09-04 at N = 0:
                 *
                 *  1. IT IS A PER-CPU COUNTER, not a per-thread one
                 *     (bw_vcore_open_set opens it on the victim CPU with
                 *     pid -1), so everything else the scheduler puts on that
                 *     core is in it.  Two runs of the same seven k values
                 *     minutes apart returned req_per_burst / k = 1.33 flat on
                 *     a quiet box and 2.4 to 61 rising with k on a busy one --
                 *     the busy reading is ambient divided by a burst count
                 *     that falls as 1/k, so it climbs with k for a reason
                 *     that has nothing to do with bursts.
                 *  2. Even quiet it reads 1.33 at k = 1, where one line is one
                 *     64 B write-combining eviction and the answer must be 1.0
                 *     by construction.  The probe's own histogram and
                 *     ordered-vector stores are offcore requests too.
                 *
                 * Voiding on it would have thrown away every burst cell of
                 * the campaign for a defect in the witness.  What the witness
                 * CAN still do is catch merging -- as a RATIO ACROSS k, which
                 * is flat when no burst held fewer buffers than it asked for.
                 * That is a comparison between cells, so the reducer owns it,
                 * beside G-burst's monotonicity and knee halves, and it is
                 * only readable on a quiet box.  ds s11 item 4 is the rule
                 * being followed: drop the failing pair, keep running, and do
                 * not tune the encoding to make it pass. */
                snprintf(nb, sizeof(nb),
                         "g_burst k=%d req_per_burst=%.3f per_line=%.3f "
                         "(recorded, NOT gated -- the witness is impure, see "
                         "the source);", e->burst_k, per, per / e->burst_k);
                note(notes, sizeof(notes), "%s", nb);
            }
            /* The family wrapped: some line was written by two bursts in one
             * window.  RECORDED, not gated -- the runner is what sizes the
             * window (ds s9 item 19), and a wrap far from a merge is not
             * automatically a merged burst.  G-burst above is what decides. */
            if (burst_wraps) {
                snprintf(nb, sizeof(nb), "burst_family_wraps=%llu;",
                         (unsigned long long)burst_wraps);
                note(notes, sizeof(notes), "%s", nb);
            }
        }

        /* G-mux (ds 2026-09-04 s5.2) -- did the kernel rotate any perf
         * handle?  One PMU, one handle, four events is the rule (ds s9 item
         * 12); below 1.0 somebody opened a second handle on the same box and
         * every count from it is a SCALED ESTIMATE.  The estimate is not
         * wrong by a little -- the 2026-09-02 iMC bug read six events on four
         * counters and every absolute count came back low by 4/6 -- so the
         * cell's perf columns are void, and because m2m_* and upi_* are half
         * the chain the cell is void with them.
         *
         * The iMC handles are DELIBERATELY doubled in this probe (the CAS
         * pair plus the RPQ quad) and have always been, so they are recorded
         * through `imc_mux_frac` in the manifest and are not judged here --
         * that would fail every cell of every run since 2026-08-18. */
        {
            double mm = e->m2m ? plat_imc_mux_frac(e->m2m) : 1.0;
            double mr = e->upi_r ? plat_imc_mux_frac(e->upi_r) : 1.0;
            double mh = e->upi_h ? plat_imc_mux_frac(e->upi_h) : 1.0;
            double worst = mm < mr ? mm : mr;
            if (mh < worst) worst = mh;
            if (worst < 0.999) {
                valid = 0;
                snprintf(nb, sizeof(nb),
                         "g_mux_fail m2m=%.4f upi_r=%.4f upi_h=%.4f;",
                         mm, mr, mh);
                note(notes, sizeof(notes), "%s", nb);
            }
        }

        /* G-clk (ds 2026-09-04 s5.2) -- the UPI link layer counts kfclks and
         * not uncore clocks, so its residency needs the link's own clock from
         * the SAME window.  CLOCKTICKS rides in slot 2 of both upi_ll
         * handles; this checks the rate it implies against the link rate the
         * manifest recorded.  A mismatch means the link changed speed inside
         * the window (L0p) and the ns conversion for that cell is wrong. */
        if (cfg->upi_sid >= 0 &&
            strcmp(HBL_UPI_SETS[cfg->upi_sid].name, "upi_ll") == 0 &&
            w0.upi_r_ok && w1.upi_r_ok && (t1 - t0) > 0.0) {
            /* Three boxes are summed into the slot, so the per-link rate is
             * the sum divided by the box count and the window. */
            const int nb_upi = plat_imc_nbox(e->upi_r);
            double hz = nb_upi > 0
                ? (double)(w1.upi_r[2] - w0.upi_r[2]) / (double)nb_upi
                  / (t1 - t0)
                : 0.0;
            snprintf(nb, sizeof(nb), "g_clk upi_kfclk_ghz=%.4f;", hz * 1e-9);
            note(notes, sizeof(notes), "%s", nb);
            /* THE REFERENCE IS THIS RUN'S FIRST READING, not a rate read out
             * of UPI_RATE_STATUS.  ds s7.4 asks for that register "if it can
             * be read", and nothing in this repo can: there is no PCICFG
             * reader for it and inventing one is how SNOOP_RESP went wrong.
             * What the gate is actually for -- the link changing speed inside
             * a campaign, which would silently rescale every UPI residency
             * after it -- is answered just as well by self-consistency, and
             * better: it needs no assumption about how the transfer rate maps
             * onto the flit clock.  The first cell that reads a rate sets the
             * reference and the manifest records it. */
            if (e->upi_kfclk_ref <= 0.0) {
                e->upi_kfclk_ref = hz;
                note(notes, sizeof(notes), "g_clk=reference;");
            } else {
                double r = hz / e->upi_kfclk_ref;
                if (r < 0.95 || r > 1.05) {
                    valid = 0;
                    snprintf(nb, sizeof(nb),
                             "g_clk_fail measured/reference=%.3f;", r);
                    note(notes, sizeof(notes), "%s", nb);
                }
            }
        }

        /* G-press -- the rung is what the manifest says it is. */
        {
            int act = 0;
            for (int i = 0; i < e->nworkers; i++) if (e->workers[i].active) act++;
            if (act != e->rung) {
                valid = 0;
                snprintf(nb, sizeof(nb), "g_press active=%d want=%d;",
                         act, e->rung);
                note(notes, sizeof(notes), "%s", nb);
            }
            /* G-press's second half: at the TOP rung, did the pool actually
             * deliver what phase 0 said this kernel and arm can?  A pool that
             * quietly under-ran compresses the whole x axis and there is no
             * other witness for it -- there is no target to miss. */
            if (e->rung == e->top_rung && cfg->ceiling_gib_s > 0.0) {
                double frac = achieved_total / cfg->ceiling_gib_s;
                snprintf(nb, sizeof(nb), "g_press_top frac=%.3f;", frac);
                note(notes, sizeof(notes), "%s", nb);
                if (frac < 0.9) {
                    valid = 0;
                    note(notes, sizeof(notes), "g_press_top_fail;");
                }
            } else if (e->rung == e->top_rung) {
                note(notes, sizeof(notes), "g_press_top=off;");
            }
            /* rev 2 (ds s7.4): the stripe this rung's workers walked.  Under
             * `fixed` it is --ws-per-core at every rung; under `pool` it is
             * pool / N, and the notes are where a reader checks that. */
            snprintf(nb, sizeof(nb), "stripe_bytes=%llu;",
                     (unsigned long long)e->stripe_bytes);
            note(notes, sizeof(notes), "%s", nb);
        }

        /* G-op -- opcode identity.  Only a CLASS group can answer it: the
         * `occ` pair counts every iA request and would read ~1 by
         * construction.  op = the lines the socket delivered this window,
         * probe included. */
        /* The class must be the PROBE's: on a cross line of rsf_bwlat (the
         * read pressure's DRD witness group run with the RS write probe) the
         * class counts the pressure and the parked rung reads 0.03 per probe
         * line -- not a lost line, a different opcode (2026-09-05). */
        int class_is_probe = 1;
        if (cfg->cha_gid == BW_PMON_TOR_DRD && cfg->vop != HBL_VOP_RD) class_is_probe = 0;
        if ((cfg->cha_gid == BW_PMON_TOR_CLFLUSH || cfg->cha_gid == BW_PMON_TOR_WCILF)
            && cfg->vop == HBL_VOP_RD) class_is_probe = 0;
        if (!class_is_probe && (cfg->cha_gid == BW_PMON_TOR_DRD ||
                                cfg->cha_gid == BW_PMON_TOR_CLFLUSH ||
                                cfg->cha_gid == BW_PMON_TOR_WCILF))
            note(notes, sizeof(notes), "g_op=n/a(class is the pressure's);");
        if (class_is_probe &&
            (cfg->cha_gid == BW_PMON_TOR_DRD ||
             cfg->cha_gid == BW_PMON_TOR_CLFLUSH ||
             cfg->cha_gid == BW_PMON_TOR_WCILF) &&
            w0.tor_ok && w1.tor_ok) {
            /* op = ONE DELIVERED LINE, and each class group counts ONE of
             * the requests that line makes -- the wb kernel's CLFlush class
             * sees its flush and its RFO class sees its seed, one each.  So
             * this divisor is the line count and NOT ins_per_sample times it,
             * unlike the aggregate gates above. */
            /* ... and only the lines whose opcode IS the class: on a cross
             * line of rsf_bwlat (RS write pressure, LS read probe, the DRD
             * class) the pressure's writes are not in this class, so the
             * divisor is the probe's lines alone (2026-09-05; with the
             * pressure counted the rung read 0.385 and was thrown out). */
            int press_in_class = 1;
            if (cfg->cha_gid == BW_PMON_TOR_DRD && cfg->press_kind != HBL_PRESS_RD) press_in_class = 0;
            if (cfg->cha_gid == BW_PMON_TOR_CLFLUSH && cfg->press_kind != HBL_PRESS_WB) press_in_class = 0;
            if (cfg->cha_gid == BW_PMON_TOR_WCILF && cfg->press_kind != HBL_PRESS_NT) press_in_class = 0;
            double ops = (press_in_class ? (double)(lines1 - lines0) : 0.0) + (double)probe_lines;
            double f = ops > 0.0 ? (double)w_tor_ins / ops : -1.0;
            snprintf(nb, sizeof(nb), "g_op class_ins_op=%.3f%s;", f,
                     press_in_class ? "" : " (probe lines only)");
            note(notes, sizeof(notes), "%s", nb);
            /* rsf_bwlat (phase 0, 2026-09-05): at the one-CHA ceiling the home
             * CHA books ~2 TOR inserts per demand read (1.98 at 31 threads
             * against 1.00 at 4) -- a re-insertion at saturation, which is a
             * RESULT about that rung and not a lost line.  Under a family
             * pool the upper bound is therefore recorded, not gated; the
             * lower bound (a line that never reached the CHA) still gates. */
            if (f < 0.9 || (f > 1.1 && cfg->pool_cha == HBL_POOL_NONE)) {
                valid = 0;
                note(notes, sizeof(notes), "g_op_fail;");
            } else if (f > 1.1) {
                note(notes, sizeof(notes), "g_op_over(recorded, not gated);");
            }
        }

        /* G-cas -- did the window's operations reach the media, and in the
         * direction the kernel claims?  One op = one delivered line. */
        /* THE PARKED RUNG IS AMBIENT-DOMINATED and G-cas cannot read it.  At
         * N = 0 the probe alone delivers a few tenths of a GiB/s, and the
         * socket's background traffic -- which the iMC counter cannot tell
         * from the probe's -- is a large fraction of that.  Phase 0 measured
         * cas_rd/op = 0.31 for the nt kernel at N = 0 against 0.02 at N = 31,
         * so the gate would reject the parked rung of every write run for
         * traffic that is not the probe's.  Recorded there, gated from the
         * first loaded rung on. */
        if (w0.imc_ok && w1.imc_ok) {
            double ops = (double)(lines1 - lines0) + (double)probe_lines;
            const int cas_gateable = (achieved_total >= 1.0);
            if (ops > 0.0) {
                double cr = (double)w_cas_rd / ops, cw = (double)w_cas_wr / ops;
                snprintf(nb, sizeof(nb), "g_cas rd=%.3f wr=%.3f;", cr, cw);
                note(notes, sizeof(notes), "%s", nb);
                /* THE FAR ARM'S WRITE BAND IS WIDER, AND FOR A MEASURED
                 * REASON.  A write whose home is the other socket pays a
                 * DIRECTORY WRITE beside the data write, so its media write
                 * count per line is about two rather than one
                 * (doc/opened_issues/wr_selfload/README.md section 2e).  The
                 * near band would reject every far write cell for a fact the
                 * project already established, so the ds's G-cas row carries
                 * the exemption explicitly rather than the code carrying it
                 * silently. */
                const int far_write = (cfg->home_socket != cfg->host_socket)
                                      && (cfg->vop != HBL_VOP_RD);
                const double cw_hi = far_write ? 2.2 : 1.2;
                /* A STORE MUST REACH MEMORY; A READ NEED NOT.
                 *
                 * The iMC counter is socket-wide, so `cas_rd/op` is a
                 * statement about the PRESSURE, not the probe -- and at a low
                 * rung the pressure legitimately does not reach memory for
                 * every line.  One worker walks a 128 MiB stripe against a
                 * 105 MiB LLC, so much of its re-read is served on chip:
                 * measured 2026-09-03, cas_rd/op is 0.74 at N = 1, 0.81 at
                 * N = 2, 0.88 at N = 3 and 0.99 by N = 31.  Gating on it
                 * rejected the entire flat foot of the read ladder -- the part
                 * that carries the "nothing queues yet" claim -- for a fact
                 * about the LLC's size.
                 *
                 * The PROBE's own reach is gated separately and better, by its
                 * per-thread L3-miss count (G-shallow above), which reads
                 * 0.99-1.00 at every rung and did reject one cell at 0.856.
                 * So the read CAS is recorded and the WRITE CAS stays a gate:
                 * an NT store or a CLFLUSH that did not move a line to memory
                 * did not do the thing being timed, and no cache can absorb
                 * it.
                 *
                 * REV 2 (ds 2026-09-03 rev 2, s5.2 G-cas; user 2026-09-04):
                 * under --stripe-split pool the READ CAS IS A GATE, [0.97,
                 * 1.2].  The reason above was the thing rev 2 removes: with
                 * the whole pool split over the released workers, no rung's
                 * re-read has a resident set to hit, and a read that did not
                 * reach DRAM is not this path's read.  The three figures of
                 * a path (saturation / bw-lat / queue bar) must describe one
                 * traffic, and "uncached" has to be measured, not assumed.
                 * 0.97 rather than 1.0 is the socket-level counter's
                 * resolution after the ambient subtraction, not headroom for
                 * hits (ds s10 item 17).  `fixed` keeps rev 1's record-only
                 * behaviour so its runs reproduce. */
                int bad = 0;
                if (cfg->vop == HBL_VOP_RD)
                    bad = cfg->stripe_pool ? (cr < 0.97 || cr > 1.2) : 0;
                else if (cfg->vop == HBL_VOP_NT) bad = (cw < 0.9 || cw > cw_hi);
                else if (cfg->vop == HBL_VOP_WB) bad = (cw < 0.9 || cw > cw_hi);
                /* rsf_bwlat: HDM is behind the CXL link, not the home iMC, so
                 * the CAS witness cannot judge reach there -- G-leak below
                 * reads the same counter as the LEAK witness instead. */
                if (cfg->mem_hdm) { bad = 0; note(notes, sizeof(notes), "g_cas=n/a(hdm);"); }
                if (bad && cas_gateable) {
                    valid = 0;
                    note(notes, sizeof(notes), "g_cas_fail;");
                } else if (bad) {
                    note(notes, sizeof(notes), "g_cas_ambient(not gated);");
                }
            }
        }
        /* ---- 5c. rsf_bwlat's gates (ds 2026-09-05 s5.2) -------------------
         * Only under a --pool-cha pool or HDM: the reach witnesses of a
         * family pool, the requester socket's snoops, the leak check and the
         * write probe's two fences.  Every one records its number; the ones
         * that gate say so. */
        if (cfg->pool_cha != HBL_POOL_NONE || cfg->mem_hdm) {
            const double press_lines = (double)(lines1 - lines0);
            const double sl          = (double)(seed1 - seed0);
            const int    loaded      = (achieved_total >= 1.0);
            /* G-reach-rd: the pressure threads' OWN L3 misses per line, from
             * --press-set levels (slot 3 = MEM_LOAD_RETIRED.L3_MISS). */
            if (cfg->press_kind == HBL_PRESS_RD) {
                if (cfg->press_sid == BW_VCORE_SET_LEVELS && w0.press_ok
                    && w1.press_ok && press_lines > 0) {
                    double m = (double)(w1.press_c[3] - w0.press_c[3]) / press_lines;
                    /* ON HDM THIS IS RECORDED, NOT GATED: MEM_LOAD_RETIRED
                     * .L3_MISS books ~0.33 of the CXL-memory loads (phase 0,
                     * 2026-09-05).  The DRAM twin keeps the gate. */
                    /* RECORDED, NOT GATED, on both memories: the pressure
                     * cores' summed L3_MISS read 0.856 per line on DRAM at
                     * 31 threads with cas_rd/op 0.988 in the same window
                     * (phase 0, 2026-09-05) -- the event undercounts under
                     * load too.  The TOR witness below is the gate. */
                    snprintf(nb, sizeof(nb), "g_reach_rd=%.3f (recorded, not gated);", m);
                    note(notes, sizeof(notes), "%s", nb);
                }
                /* THE HDM REACH WITNESS: the home CHA's IA_MISS_DRD inserts
                 * per delivered line, in the tor_drd run.  The pressure is on
                 * the home socket (LS) and so is the LS read probe, so the
                 * socket-1 class sum divided by both actors' lines is ~1 when
                 * every read missed the LLC and reached the CHA. */
                if (cfg->cha_gid == BW_PMON_TOR_DRD && w0.tor_ok && w1.tor_ok
                    && press_lines > 0) {
                    double lines_tot = press_lines
                        + (cfg->vop == HBL_VOP_RD ? (double)probe_lines : 0.0);
                    double mm = (double)w_tor_ins / lines_tot;
                    snprintf(nb, sizeof(nb), "g_reach_rd_tor=%.3f;", mm);
                    note(notes, sizeof(notes), "%s", nb);
                    /* Lower bound only: an over-count is the saturated
                     * CHA's re-insertion (see G-op above), not a miss. */
                    if (loaded && mm < 0.9) {
                        valid = 0;
                        note(notes, sizeof(notes), "g_reach_rd_tor_fail;");
                    }
                }
            }
            /* G-reach-wr: home RRQ inserts per seeded line, home WBQ inserts
             * per flushed line.  Only the groups that carry those slots on
             * the HOME socket can judge; the others record nothing. */
            if ((cfg->press_kind == HBL_PRESS_WB || cfg->press_kind == HBL_PRESS_ST)
                && w0.tor_ok && w1.tor_ok && press_lines > 0
                && (cfg->press_kind == HBL_PRESS_ST || sl > 0)) {
                const int hsk = cfg->home_socket;
                /* st has no seed step: every delivered line is one RFO, so
                 * the RRQ divisor is the line count; its write-backs are the
                 * RS cache's evictions, on the cache's schedule, so the WBQ
                 * ratio is recorded and not gated (ds rev 4). */
                const double seeded = (cfg->press_kind == HBL_PRESS_ST) ? (double)press_lines : (double)sl;
                /* The RS write probe's own RFO and writeback land in the same
                 * home queues: at N = 1 the probe delivers as many lines as
                 * the pressure and the ratio read 1.9 (phase 0, 2026-09-05). */
                const double pw = (cfg->vop == HBL_VOP_WRRFO) ? (double)probe_lines : 0.0;
                double rrq = -1.0, wbq = -1.0;
                if (cfg->cha_gid == BW_PMON_TORQ_REMOTE) {
                    rrq = (double)(w1.tor_ins[hsk] - w0.tor_ins[hsk]) / (seeded + pw);
                    wbq = (double)(w1.cha_ev3[hsk] - w0.cha_ev3[hsk]) / (press_lines + pw);
                } else if (cfg->cha_gid == BW_PMON_TORQ_WBQ) {
                    wbq = (double)(w1.tor_ins[hsk] - w0.tor_ins[hsk]) / (press_lines + pw);
                    rrq = (double)(w1.cha_ev2[hsk] - w0.cha_ev2[hsk]) / (seeded + pw);
                }
                if (rrq >= 0.0) {
                    snprintf(nb, sizeof(nb), "g_reach_wr rrq=%.3f wbq=%.3f;",
                             rrq, wbq);
                    note(notes, sizeof(notes), "%s", nb);
                    if (cfg->press_kind == HBL_PRESS_WB
                        && loaded && (rrq < 0.9 || rrq > 1.2 || wbq < 0.9 || wbq > 1.2)) {
                        valid = 0;
                        note(notes, sizeof(notes), "g_reach_wr_fail;");
                    } else if (cfg->press_kind == HBL_PRESS_ST && loaded && rrq < 0.9) {
                        valid = 0;
                        note(notes, sizeof(notes), "g_reach_wr_fail(st: rrq);");
                    }
                }
            }
            /* G-ipq: the REQUESTER socket's snoops received per pressure line.
             * Socket 0 is the RS on this box (the sock0_* columns carry the
             * raw sums).  Gated on the write pressure, recorded on the read. */
            if (w0.tor_ok && w1.tor_ok && press_lines > 0) {
                const int rs = 0;
                double ipq = -1.0;
                if (cfg->cha_gid == BW_PMON_RS_IPQ)
                    ipq = (double)(w1.tor_ins[rs] - w0.tor_ins[rs]) / press_lines;
                else if (cfg->cha_gid == BW_PMON_TORQ_REMOTE)
                    ipq = (double)(w1.cha_ev2[rs] - w0.cha_ev2[rs]) / press_lines;
                else if (cfg->cha_gid == BW_PMON_TORQ_WBQ)
                    ipq = (double)(w1.cha_ev3[rs] - w0.cha_ev3[rs]) / press_lines;
                if (ipq >= 0.0) {
                    /* RECORDED, NOT GATED.  The ds pre-registered one
                     * back-invalidation per insert ([0.5, 1.5]); phase 0
                     * (2026-09-05) measured 0.19-0.29 snoops per pressure
                     * line under the write pressure.  That refutes the
                     * pre-registration and is itself the result -- a gate on
                     * a mechanism hypothesis would delete the data that
                     * answers it (ds s6). */
                    snprintf(nb, sizeof(nb), "g_ipq=%.3f (recorded, not gated);", ipq);
                    note(notes, sizeof(notes), "%s", nb);
                }
            }
            /* G-leak: nothing this window did reached the home socket's DRAM
             * (HDM is behind the link; a CAS here is a line that went to the
             * wrong memory). */
            if (cfg->mem_hdm && w0.imc_ok && w1.imc_ok) {
                /* THE AMBIENT IS SUBTRACTED, and it is measured, not guessed:
                 * with the probe alone on HDM the home socket's iMC still
                 * counted ~5 M CAS per second (phase 0, 2026-09-05) -- the
                 * box's background, present in the DRAM smokes at the same
                 * rate.  The parked cell (N = 0, rep 1 runs first) records
                 * that rate once per run and every loaded cell takes it off
                 * before dividing.  A mis-placed pool would read ~1 per op,
                 * so the bar is 0.10 net, not 0.05 raw (ds s5.2 G-leak). */
                static double amb_cas_per_s = -1.0;
                double raw = (double)(w_cas_rd + w_cas_wr);
                if (e->rung == 0 && t1 > t0) {
                    amb_cas_per_s = raw / (t1 - t0);
                    snprintf(nb, sizeof(nb), "g_leak_ambient=%.3fM/s;",
                             amb_cas_per_s * 1e-6);
                    note(notes, sizeof(notes), "%s", nb);
                } else if (loaded) {
                    double ops = press_lines + (double)probe_lines;
                    double net = raw - (amb_cas_per_s > 0.0
                                        ? amb_cas_per_s * (t1 - t0) : 0.0);
                    double lk = ops > 0.0 ? net / ops : -1.0;
                    /* RECORDED, NOT GATED (2026-09-05).  The pool's placement
                     * on the HDM node is proven per page by bw_alloc, so a
                     * mis-placed pool cannot be what this counts; phase 0
                     * read ~0.03 net CAS per HDM line under the read pressure
                     * and ~0.2 under the write pressure on the HOME socket's
                     * iMC -- a real side effect of remote HDM writes, and a
                     * finding for the results doc, not a gate. */
                    snprintf(nb, sizeof(nb), "g_leak=%.3f (raw %.3f%s; recorded, not gated);", lk,
                             raw / (ops > 0.0 ? ops : 1.0),
                             amb_cas_per_s > 0.0 ? "" : ", no ambient yet");
                    note(notes, sizeof(notes), "%s", nb);
                }
            }
            /* G-fence-wr: both halves of the write probe waited for something
             * (four empty frames each, the same bar G-fence uses).  The
             * cross-kernel half of the ds's rule -- t_rfo against the LS read
             * floor -- is a comparison between runs and lives in the reducer. */
            if (cfg->vop == HBL_VOP_WRRFO) {
                double frame_ns = (double)host_tsc_to_ns(solo_frame);
                snprintf(nb, sizeof(nb), "g_fence_wr rfo_p50=%.1f wb_p50=%.1f "
                         "frame=%.1f;", db.rfo_p50, db.wb_p50, frame_ns);
                note(notes, sizeof(notes), "%s", nb);
                if (!(frame_ns > 0.0 && db.rfo_p50 >= 4.0 * frame_ns
                      && db.wb_p50 >= 4.0 * frame_ns)) {
                    valid = 0;
                    note(notes, sizeof(notes), "g_fence_wr_fail;");
                }
            }
        }
        if (co_parked != 0) valid = 0;
        snprintf(nb, sizeof(nb), "ins_per_sample=%.0f;", ins_per_sample);
        note(notes, sizeof(notes), "%s", nb);
        snprintf(nb, sizeof(nb), "n=%d ach_total=%.2f probe=%.3f po_lines=%llu "
                 "s=%.3f;", e->rung, achieved_total, probe_gib_s,
                 (unsigned long long)po_lines, press_scale);
        note(notes, sizeof(notes), "%s", nb);
    }

    /* ---- raw.csv row ---------------------------------------------------- */
    char cpu_list[1024];
    {
        size_t off = 0;
        for (int i = 0; i < e->nworkers && off < sizeof(cpu_list) - 64; i++)
            off += (size_t)snprintf(cpu_list + off, sizeof(cpu_list) - off,
                                    "%s%d", i ? "," : "", e->workers[i].cpu);
    }
    char victim_target[32];
    snprintf(victim_target, sizeof(victim_target), "dram:%d", cfg->mem_node);

    char imc_rd[32], imc_wr[32], tor_ins[32], tor_occ[32];
    if (w0.imc_ok && w1.imc_ok) {
        snprintf(imc_rd, sizeof(imc_rd), "%" PRIu64, w_cas_rd);
        snprintf(imc_wr, sizeof(imc_wr), "%" PRIu64, w_cas_wr);
    } else { imc_rd[0] = imc_wr[0] = '\0'; }
    if (w0.tor_ok && w1.tor_ok) {
        snprintf(tor_ins, sizeof(tor_ins), "%" PRIu64, w_tor_ins);
        snprintf(tor_occ, sizeof(tor_occ), "%" PRIu64, w_tor_occ);
    } else { tor_ins[0] = tor_occ[0] = '\0'; }
    char solo_ch[32];
    if (solo_cas_hop >= 0.0) snprintf(solo_ch, sizeof(solo_ch), "%.4f", solo_cas_hop);
    else solo_ch[0] = '\0';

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

    char ev2h[32], ev3h[32], tor_ih[32], tor_oh[32];
    char m2m_dl[32], m2m_du[32], m2m_rd[32], m2m_wr[32], wpq_o[32];
    if (w0.tor_ok && w1.tor_ok) {
        snprintf(tor_ih, sizeof(tor_ih), "%" PRIu64, w_tor_ins_h);
        snprintf(tor_oh, sizeof(tor_oh), "%" PRIu64, w_tor_occ_h);
        snprintf(ev2h, sizeof(ev2h), "%" PRIu64, w_ev2_h);
        snprintf(ev3h, sizeof(ev3h), "%" PRIu64, w_ev3_h);
    } else { tor_ih[0] = tor_oh[0] = ev2h[0] = ev3h[0] = '\0'; }
    /* THE FOUR LEGACY COLUMNS BELONG TO THE `dir` SET ALONE (ds 2026-09-04
     * s7.2).  They are named for their events -- DIRECTORY_LOOKUP,
     * DIRECTORY_UPDATE, IMC_READS, IMC_WRITES -- and every run before
     * 2026-09-04 programmed exactly those.  Filling them from whichever set
     * --m2m-set selected would put TRACKER_OCCUPANCY under `m2m_dir_lookup`,
     * where a reducer that has read this schema since 2026-09-02 would divide
     * it by the op count and report ~27 directory lookups per operation.  The
     * generic m2m_s0..s3 carry the selected set for every set including
     * `dir`, so nothing is lost. */
    if (w0.m2m_ok && w1.m2m_ok && cfg->m2m_sid == 0) {
        snprintf(m2m_dl, sizeof(m2m_dl), "%" PRIu64, w_m2m[0]);
        snprintf(m2m_du, sizeof(m2m_du), "%" PRIu64, w_m2m[1]);
        snprintf(m2m_rd, sizeof(m2m_rd), "%" PRIu64, w_m2m[2]);
        snprintf(m2m_wr, sizeof(m2m_wr), "%" PRIu64, w_m2m[3]);
    } else { m2m_dl[0] = m2m_du[0] = m2m_rd[0] = m2m_wr[0] = '\0'; }
    if (w0.rpq_ok && w1.rpq_ok) snprintf(wpq_o, sizeof(wpq_o), "%" PRIu64, w_wpq_occ);
    else wpq_o[0] = '\0';

    char row[8192];
    snprintf(row, sizeof(row),
             "%d,%s,%d,%.3f,%.4f,%.4f,%d,%d,\"%s\",%d,"
             "%" PRIu64 ",%" PRIu64 ",%" PRIu64 ","
             "%d,%d,%d,%s,%" PRIu64 ",%llu,%d,%" PRIu64 ","
             "%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.4f,"
             "%s,%s,%s,%s,%s,%s,%s,"
             "%s,%s,%s,%s,%s,%s,%" PRIu64 ",%s,%s,%s,%s,"
             "%d,%.4f,%s,\"%s\",%s,%.4f,%s,%.3f,%.4f,%" PRIu64
             ",%.4f,%.4f,%.4f,%.4f"
             ",%s,%s,%s,%s,%s,%s,%s,%s,%s"
             ",%s,%s,%" PRIu64,
             /* schema 10 (was 9 until 2026-09-04's queue-chain census; the
              * bump is APPEND-ONLY, so a schema-9 reader that indexes by name
              * still reads every column it knew).  target_bw_gib_s is -2 on a
              * threads row: -1 already means "unpaced with a target list",
              * and a reader must be able to tell the two apart without
              * opening the manifest. */
             12, e->run_id, rep,
             threads_mode ? -2.0 : (unpaced ? -1.0 : target), achieved, cov,
             /* *_node is where the MEMORY is, *_socket where the CPUs are.
              * They differ on a cross-socket row (--mem-node != --host-node). */
             cfg->host_socket, cfg->mem_node, cpu_list, e->nworkers,
             (uint64_t)e->pbuf->bytes, cfg->chunk, (lines1 - lines0) * HBL_LINE,
             cfg->victim_cpu,
             cfg->host_socket, cfg->mem_node, victim_target,
             (uint64_t)e->vring->bytes, (unsigned long long)cfg->ring_seed,
             cfg->hops, dc.nsamples,
             dc.p50, dc.p95, dc.p99, dc.mean, db.p50, da.p50, delta, overlap,
             imc_rd, imc_wr, tor_ins, tor_occ, "", "", "",
             /* THE NAME THE USER GAVE, not the group's own.  Five of the
              * census's seven chain names resolve onto existing sfb_cms_*
              * groups (ds 2026-09-04 s5.1), and BW_PMON_GROUP_NAMES would
              * write `sfb_cms_rx_ad` for a run that said `cms_rx_ad` -- which
              * is the string the reducer dispatches that chain segment on, so
              * the segment would simply never be found.  For every name that
              * is not one of those five the two strings are identical, so no
              * earlier run's column changes. */
             cfg->cha_group, ev2, ev3,
             rpq_i, rpq_o, wpq_i, vcore_khz(cfg->victim_cpu),
             vc_clk, vc_occ, vc_ins, vc_l1d,
             valid, t1 - t0, solo_ch, notes,
             cfg->expect, lv.ok ? lv.miss : -1.0,
             cfg->interf_group_s, e->ipool ? cfg->interf_target : 0.0,
             e->i_achieved, e->i_skipped,
             colv.ok ? colv.l1 : -1.0, colv.ok ? colv.l2 : -1.0,
             colv.ok ? colv.l3 : -1.0, colv.ok ? colv.miss : -1.0,
             tor_ih, tor_oh, ev2h, ev3h, m2m_dl, m2m_du, m2m_rd, m2m_wr,
             wpq_o,
             /* schema 8 (ds 2026-09-03 s7.2): what the pressure DID, in the
              * row rather than only in the manifest.  A wb row and a wr row
              * are the same shape and different experiments, and the reducer
              * joins six run directories -- a mislabelled family would
              * otherwise be invisible until the numbers disagreed. */
             cfg->pressure_dir, cfg->flush_insn, seed1 - seed0);

    /* ---- schema 9's appended columns (ds 2026-09-03 s7.2) --------------- */
    /* A SEPARATE BUFFER, joined at emission.  The schema-8 snprintf above is
     * already at the limit of what one format string can be read as, and the
     * two halves are two different contracts: everything above reproduces
     * byte for byte on a `--targets` run, everything here is the thread
     * ladder's.  A target-mode row still fills every column -- with its
     * not-applicable value, never with a plausible zero. */
    char row2[4096];
    {
        char cpus_act[512];
        {
            size_t off = 0;
            int nact = 0;
            for (int i = 0; i < e->nworkers && off < sizeof(cpus_act) - 16; i++) {
                if (threads_mode && !e->workers[i].active) continue;
                off += (size_t)snprintf(cpus_act + off, sizeof(cpus_act) - off,
                                        "%s%d", nact ? ";" : "",
                                        e->workers[i].cpu);
                nact++;
            }
            if (!nact) cpus_act[0] = '\0';
        }
        const char *op_s   = cfg->vop == HBL_VOP_RD ? "rd"
                           : (cfg->vop == HBL_VOP_NT && cfg->probe_burst)
                             ? "nt_burst"
                           : cfg->vop == HBL_VOP_NT ? "nt"
                           : cfg->vop == HBL_VOP_WRRFO ? "wr_rfo_wb"
                           : (cfg->vop == HBL_VOP_WB ||
                              cfg->vop == HBL_VOP_WB_OLD) ? "wb" : "chase";
        const char *fence_s = cfg->vop == HBL_VOP_RD ? "lfence"
                            : (cfg->vop != HBL_VOP_CHASE) ? "mfence" : "none";
        /* The per-CHA blocks are EMPTY on a target row, because there was no
         * per-CHA snapshot to difference -- an empty cell, not a zero. */
        char xb[1024]; xb[0] = '\0';
        if (threads_mode) {
            size_t o = 0;
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(xb + o, sizeof(xb) - o, "%llu,",
                                      (unsigned long long)xr_co.x[q]);
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(xb + o, sizeof(xb) - o, "%llu,",
                                      (unsigned long long)xr_po.x[q]);
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(xb + o, sizeof(xb) - o, "%.1f,",
                                      xr_co.ctl_mean[q]);
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(xb + o, sizeof(xb) - o, "%.1f,",
                                      xr_co.ctl_sd[q]);
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(xb + o, sizeof(xb) - o, "%.1f,",
                                      xr_po.ctl_mean[q]);
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(xb + o, sizeof(xb) - o, "%llu,",
                                      (unsigned long long)xhr_co.x[q]);
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(xb + o, sizeof(xb) - o, "%llu,",
                                      (unsigned long long)xhr_po.x[q]);
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(xb + o, sizeof(xb) - o, "%.1f,",
                                      xhr_co.ctl_mean[q]);
            if (o && xb[o - 1] == ',') xb[o - 1] = '\0';
        } else {
            snprintf(xb, sizeof(xb), ",,,,,,,,,,,,,,,,,,,,,,,,,,,,,,,");
        }
        /* own_s0..3: the tid-filtered group's four slots, socket-summed on the
         * requester.  The filter already removed every other core, so the sum
         * IS the probe's own -- and it is empty in a run with no tid, because
         * the same four columns from an unfiltered run would be the socket's. */
        char ob[256];
        if (threads_mode && e->cha_tid >= 0 && w0.tor_ok && w1.tor_ok)
            snprintf(ob, sizeof(ob), "%llu,%llu,%llu,%llu",
                     (unsigned long long)w_tor_occ,
                     (unsigned long long)w_tor_ins,
                     (unsigned long long)w_ev2, (unsigned long long)w_ev3);
        else
            snprintf(ob, sizeof(ob), ",,,");

        char p25[32], p75[32], hs[32], pl[32], pg[32], rk[32];
        char pcha[16], pchah[16], fm[16], fl[32], pol[32];
        if (threads_mode) {
            snprintf(p25, sizeof(p25), "%.1f", dc.p25);
            snprintf(p75, sizeof(p75), "%.1f", dc.p75);
            snprintf(hs,  sizeof(hs),  "%llu",
                     (unsigned long long)dc.nsamples);
            snprintf(pl,  sizeof(pl),  "%llu",
                     (unsigned long long)probe_lines);
            snprintf(pg,  sizeof(pg),  "%.4f", probe_gib_s);
            snprintf(rk,  sizeof(rk),  "%u", probe_raw_k);
            snprintf(pcha, sizeof(pcha), "%d", e->probe_cha);
            snprintf(pchah, sizeof(pchah), "%d", e->probe_cha_home);
            snprintf(fm,  sizeof(fm),  "%d", e->fam.m);
            snprintf(fl,  sizeof(fl),  "%llu",
                     (unsigned long long)(1ULL << e->fam.m));
            snprintf(pol, sizeof(pol), "%llu", (unsigned long long)po_lines);
        } else {
            p25[0] = p75[0] = hs[0] = pl[0] = pg[0] = rk[0] = '\0';
            pcha[0] = pchah[0] = fm[0] = fl[0] = pol[0] = '\0';
        }
        snprintf(row2, sizeof(row2),
                 ",%s,%d,\"%s\",%s,%s,%.1f,%s,%s,%.4f,%s,%s,%s,%s,"
                 "%s,%s,%s,%s,%s,%s,%s",
                 threads_mode ? "threads" : "target",
                 threads_mode ? e->rung : e->nworkers,
                 cpus_act, op_s, fence_s,
                 (double)host_tsc_to_ns(probe_frame),
                 pl, pg, achieved_total, p25, p75, hs, rk,
                 pcha, pchah, fm, fl, pol, xb, ob);
    }
    /* ---- schema 10's appended columns (ds 2026-09-04 s7.2) ------------- */
    /* A THIRD buffer for the same reason there is a second: three contracts,
     * three format strings.  Everything here is empty or a not-applicable
     * literal on any argv that names none of the census's flags. */
    char row3[2048];
    {
        /* Each block of four is EMPTY when its handle never opened.  A zero
         * would read as a measured zero, and on a queue-depth accumulator
         * that is the answer several of the ds's hypotheses are hoping for
         * (s6 items 2, 9) -- so it must never be manufactured.
         *
         * FOUR FIELDS IS THREE COMMAS.  Each block is spliced into row3 at a
         * single %s, so the block's own commas ARE its field separators and
         * an extra one adds a column: on the first live run these four blocks
         * wrote ",,,," and the row came out 164 fields against a 160-field
         * header, shifting every column from `vcore_set` on.  The populated
         * branch builds "a,b,c,d," and strips the trailing comma; the empty
         * branch must produce the same width by hand. */
        char m2mb[160]; size_t o = 0;
        if (w0.m2m_ok && w1.m2m_ok)
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(m2mb + o, sizeof(m2mb) - o, "%llu,",
                                      (unsigned long long)(w1.m2m[q] - w0.m2m[q]));
        else o += (size_t)snprintf(m2mb, sizeof(m2mb), ",,,,");
        /* plat_imc_mux_frac() returns 1.0 on a NULL handle, and 1.0 is the
         * value gate G-mux accepts -- so a handle that never opened would
         * report "no multiplexing" instead of "no counters". */
        if (e->m2m)
            snprintf(m2mb + o, sizeof(m2mb) - o, "%.4f",
                     plat_imc_mux_frac(e->m2m));
        else m2mb[o] = '\0';

        /* ONLY THE SLOTS THE SET PROGRAMS GET A VALUE.  A handle opened with
         * two events leaves slots 2 and 3 of the snapshot at zero, and a zero
         * in `upi_r3` is indistinguishable from a queue that took no inserts
         * -- which is a reading several of the ds's expectations are looking
         * for (s6 items 8, 9).  The unprogrammed slots stay EMPTY. */
        const int nur = upis_nreq(cfg), nuh = upis_nhome(cfg);
        char urb[160]; o = 0;
        for (int q = 0; q < 4; q++) {
            if (q < nur && w0.upi_r_ok && w1.upi_r_ok)
                o += (size_t)snprintf(urb + o, sizeof(urb) - o, "%llu,",
                                      (unsigned long long)(w1.upi_r[q] - w0.upi_r[q]));
            else o += (size_t)snprintf(urb + o, sizeof(urb) - o, ",");
        }
        if (o && urb[o - 1] == ',') urb[o - 1] = '\0';

        char uhb[160]; o = 0;
        for (int q = 0; q < 4; q++) {
            if (q < nuh && w0.upi_h_ok && w1.upi_h_ok)
                o += (size_t)snprintf(uhb + o, sizeof(uhb) - o, "%llu,",
                                      (unsigned long long)(w1.upi_h[q] - w0.upi_h[q]));
            else o += (size_t)snprintf(uhb + o, sizeof(uhb) - o, ",");
        }
        if (o && uhb[o - 1] == ',') uhb[o - 1] = '\0';

        /* WORSE OF THE TWO HANDLES, not their mean: the column exists to
         * fail gate G-mux, and a mean would let one multiplexed handle hide
         * behind a clean one. */
        char umf[32];
        if (e->upi_r || e->upi_h) {
            double a = e->upi_r ? plat_imc_mux_frac(e->upi_r) : 1.0;
            double b = e->upi_h ? plat_imc_mux_frac(e->upi_h) : 1.0;
            snprintf(umf, sizeof(umf), "%.4f", a < b ? a : b);
        } else umf[0] = '\0';

        char pcb[160]; o = 0;
        if (wp0.press_ok && wp1.press_ok)
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(pcb + o, sizeof(pcb) - o, "%llu,",
                                      (unsigned long long)(wp1.press_c[q] - wp0.press_c[q]));
        else snprintf(pcb, sizeof(pcb), ",,,");   /* FOUR fields = THREE commas */
        if (o && pcb[o - 1] == ',') pcb[o - 1] = '\0';

        char pcc[160]; o = 0;
        if (w0.press_ok && w1.press_ok)
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(pcc + o, sizeof(pcc) - o, "%llu,",
                                      (unsigned long long)(w1.press_c[q] - w0.press_c[q]));
        else snprintf(pcc, sizeof(pcc), ",,,");   /* FOUR fields = THREE commas */
        if (o && pcc[o - 1] == ',') pcc[o - 1] = '\0';

        /* CHA X's tile under a SECOND name.  Same four numbers as
         * x_s0_co..x_s3_co, and the duplication is deliberate: under a CMS
         * group those columns are a mesh stop's queue and reading them
         * through the ingress vocabulary the x_* names came from would put a
         * tile's egress into a column a reader takes for a CHA's IRQ.  The
         * reducer picks the name that matches `cha_group`. */
        char xtb[256];
        if (threads_mode && bw_pmon_sfb_is_census(cfg->cha_gid)) {
            o = 0;
            for (int q = 0; q < 4; q++)
                o += (size_t)snprintf(xtb + o, sizeof(xtb) - o, "%llu,",
                                      (unsigned long long)xr_co.x[q]);
            if (o && xtb[o - 1] == ',') xtb[o - 1] = '\0';
        } else snprintf(xtb, sizeof(xtb), ",,,");

        snprintf(row3, sizeof(row3),
                 ",%s,%s"          /* m2m_set + four slots + mux            */
                 ",%s,%s,%s,%s"    /* upi_set + req four + home four + mux  */
                 ",%s,%s,%d"       /* vcore_set, press_set, press_ncpu      */
                 ",%s,%s"          /* press co_run four + press_only four   */
                 ",%s"             /* CHA X's tile, four slots              */
                 ",%d,%llu",       /* burst_k, burst_count                  */
                 cfg->m2m_set, m2mb,
                 cfg->upi_set, urb, uhb, umf,
                 vcore_set_name(cfg), cfg->press_set, e->press_ncpu,
                 pcc, pcb, xtb,
                 e->burst_k, (unsigned long long)e->burst_count);
    }
    /* ---- schema 11's appended columns (rsf_bwlat, ds 2026-09-05 s7.2) --- */
    char row4[1024];
    {
        char cy[8];
        snprintf(cy, sizeof cy, "%d", e->cha_y);
        /* The wr_rs probe's two halves: EMPTY on every other kernel (a -1
         * would parse as a latency). */
        char tr[8][32];
        const double tv[8] = { dc.rfo_mean, dc.rfo_p25, dc.rfo_p50, dc.rfo_p75,
                               dc.wb_mean,  dc.wb_p25,  dc.wb_p50,  dc.wb_p75 };
        for (int q = 0; q < 8; q++) {
            if (cfg->vop == HBL_VOP_WRRFO && tv[q] >= 0.0)
                snprintf(tr[q], sizeof tr[q], "%.1f", tv[q]);
            else tr[q][0] = '\0';
        }
        /* Per-socket sums of the co_run window, slots 0..3.  FOUR fields are
         * THREE commas when the sampler never opened. */
        char sk[2][160];
        for (int sock = 0; sock < 2; sock++) {
            if (w0.tor_ok && w1.tor_ok) {
                snprintf(sk[sock], sizeof sk[sock], "%llu,%llu,%llu,%llu",
                         (unsigned long long)(w1.tor_occ[sock] - w0.tor_occ[sock]),
                         (unsigned long long)(w1.tor_ins[sock] - w0.tor_ins[sock]),
                         (unsigned long long)(w1.cha_ev2[sock] - w0.cha_ev2[sock]),
                         (unsigned long long)(w1.cha_ev3[sock] - w0.cha_ev3[sock]));
            } else snprintf(sk[sock], sizeof sk[sock], ",,,");
        }
        snprintf(row4, sizeof row4,
                 ",%s,%d,%d,%d,%s,%s,%s,%d,%llu,%llu"
                 ",%s,%s,%s,%s,%s,%s,%s,%s"
                 ",%s,%s"
                 ",%d,%s,%d,%llu,%llu,%.3f,%.3f",   /* schema 12: the peer */
                 cfg->mem_kind, cfg->home_socket, cfg->press_node,
                 cfg->host_node, cfg->probe_kind_s, cfg->pool_cha_s, cy,
                 cfg->pool_windows,
                 (unsigned long long)e->pool_cha_bytes,
                 (unsigned long long)e->pool_lines,
                 tr[0], tr[1], tr[2], tr[3], tr[4], tr[5], tr[6], tr[7],
                 sk[0], sk[1],
                 cfg->peer_cpu, cfg->peer_mode_s, cfg->peer_depth,
                 (unsigned long long)peer_lines_po,
                 (unsigned long long)peer_lines_co,
                 peer_secs_po, peer_secs_co);
    }
    {
        /* Once per run: the header and the row must have the same width. */
        static int checked = 0;
        if (!checked) {
            checked = 1;
            char joined[16384];
            snprintf(joined, sizeof(joined), "%s%s%s%s", row, row2, row3, row4);
            int nh = hbl_csv_fields(HBL_CSV_HEADER);
            int nr = hbl_csv_fields(joined);
            if (nh != nr) {
                fprintf(stderr, "[csv] SCHEMA MISMATCH: header %d fields, "
                        "row %d fields -- every column after the divergence "
                        "is mislabelled\n", nh, nr);
                fprintf(lf, "csv_schema_mismatch header=%d row=%d\n", nh, nr);
            } else {
                fprintf(lf, "csv_schema_fields=%d\n", nh);
            }
        }
    }
    plat_report_csv_row(e->ctx->rep, "%s%s%s%s", row, row2, row3, row4);

    /* ---- per-cell raw log ------------------------------------------------ */
    /* lf was opened at the top of the cell; finish the record here. */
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
            "(samples=%llu cas_rd=%llu cas/hop=%.2f tor/hop=%.2f "
            "elapsed=%.2fs us/sample=%.1f)\n",
            db.p50, db.p95, db.p99, db.mean,
            (unsigned long long)db.nsamples,
            (unsigned long long)solo_cas_rd, solo_cas_hop, solo_tor_hop,
            solo_b_elapsed,
            solo_b_elapsed > 0 ? solo_b_elapsed * 1e6
                                 / (double)db.nsamples : -1.0);
    fprintf(lf, "solo_after p50=%.1f p95=%.1f p99=%.1f mean=%.1f "
            "(elapsed=%.2fs)\n",
            da.p50, da.p95, da.p99, da.mean, solo_a_elapsed);
    fprintf(lf, "delta_p50=%.1f ns (co - median(solo))\n", delta);
    fprintf(lf, "imc co cas_rd=%llu cas_wr=%llu; cha[%s] s1 ins=%llu occ=%llu "
            "ev2=%llu ev3=%llu\n",
            (unsigned long long)w_cas_rd, (unsigned long long)w_cas_wr,
            BW_PMON_GROUP_NAMES[cfg->cha_gid],
            (unsigned long long)w_tor_ins, (unsigned long long)w_tor_occ,
            (unsigned long long)w_ev2, (unsigned long long)w_ev3);
    fprintf(lf, "cha[%s] home(s%d) ins=%llu occ=%llu ev2=%llu ev3=%llu; "
            "m2m(s%d) dir_lookup=%llu dir_update=%llu imc_rd=%llu imc_wr=%llu\n",
            BW_PMON_GROUP_NAMES[cfg->cha_gid], cfg->mem_node,
            (unsigned long long)w_tor_ins_h, (unsigned long long)w_tor_occ_h,
            (unsigned long long)w_ev2_h, (unsigned long long)w_ev3_h,
            cfg->mem_node,
            (unsigned long long)w_m2m[0], (unsigned long long)w_m2m[1],
            (unsigned long long)w_m2m[2], (unsigned long long)w_m2m[3]);
    fprintf(lf, "imc wpq_occ=%llu\n", (unsigned long long)w_wpq_occ);
    fprintf(lf, "imc rpq ins=%llu occ=%llu wpq_ins=%llu; vcore clk=%llu "
            "offc_occ=%llu offc_ins=%llu l1d_pend=%llu khz=%llu\n",
            (unsigned long long)w_rpq_ins, (unsigned long long)w_rpq_occ,
            (unsigned long long)w_wpq_ins, (unsigned long long)w_vc_clk,
            (unsigned long long)w_vc_occ, (unsigned long long)w_vc_ins,
            (unsigned long long)w_vc_l1d,
            (unsigned long long)vcore_khz(cfg->victim_cpu));
    if (threads_mode) {
        fprintf(lf, "rung n=%d cpus_active=%d po_window=%.3fs po_lines=%llu "
                "press_scale=%.4f\n", e->rung,
                (int)(e->rung), po_secs, (unsigned long long)po_lines,
                press_scale);
        fprintf(lf, "probe op=%d frame=%llu ticks (%.1f ns) lines=%llu "
                "gib_s=%.4f hist_n=%llu over=%llu raw_k=%u raw_n=%u\n",
                cfg->vop, (unsigned long long)probe_frame,
                (double)host_tsc_to_ns(probe_frame),
                (unsigned long long)probe_lines, probe_gib_s,
                (unsigned long long)dc.nsamples,
                (unsigned long long)probe_hist_over,
                probe_raw_k, probe_raw_n);
        fprintf(lf, "achieved_total=%.4f (press %.4f + probe %.4f) "
                "p25=%.1f p50=%.1f p75=%.1f p95=%.1f\n",
                achieved_total, achieved, probe_gib_s,
                dc.p25, dc.p50, dc.p75, dc.p95);
        fprintf(lf, "cha X=%d ctl_n=%d  co  ins=%llu occ=%llu "
                "ctl_mean_ins=%.1f ctl_sd_ins=%.1f\n",
                e->probe_cha, xr_co.nctl,
                (unsigned long long)xr_co.x[HBL_SLOT_INS],
                (unsigned long long)xr_co.x[HBL_SLOT_OCC],
                xr_co.ctl_mean[HBL_SLOT_INS], xr_co.ctl_sd[HBL_SLOT_INS]);
        fprintf(lf, "cha X=%d          po  ins=%llu occ=%llu "
                "ctl_mean_ins=%.1f  x_ins_frac=%.3f own_ins_frac=%.3f\n",
                e->probe_cha,
                (unsigned long long)xr_po.x[HBL_SLOT_INS],
                (unsigned long long)xr_po.x[HBL_SLOT_OCC],
                xr_po.ctl_mean[HBL_SLOT_INS], x_ins_frac, own_ins_frac);
        fprintf(lf, "cha Xhome=%d co ins=%llu occ=%llu; po ins=%llu occ=%llu\n",
                e->probe_cha_home,
                (unsigned long long)xhr_co.x[HBL_SLOT_INS],
                (unsigned long long)xhr_co.x[HBL_SLOT_OCC],
                (unsigned long long)xhr_po.x[HBL_SLOT_INS],
                (unsigned long long)xhr_po.x[HBL_SLOT_OCC]);
        /* The whole per-CHA picture, long format: one row per box per window.
         * The CSV can only carry X and the control's two moments; the census
         * is what says whether the control was a population or one busy
         * neighbour (ds s7.1 `cha_rows.csv`). */
        FILE *cr = plat_report_raw(e->ctx->rep, "cha_rows.csv");
        if (cr) {
            if (ftello(cr) <= 0)
                fprintf(cr, "cell,rep,rung,window,sock,cha,s0,s1,s2,s3\n");
            for (int sk = 0; sk < PLAT_CHA_SAMPLER_MAX_SOCKETS; sk++)
                for (int ci = 0; ci < e->cha_nids[sk]; ci++) {
                    const int c = e->cha_ids[sk][ci];
                    fprintf(cr, "%d,%d,%d,po,%d,%d", e->order_index, rep,
                            e->rung, sk, c);
                    for (int q = 0; q < 4; q++)
                        fprintf(cr, ",%llu", (unsigned long long)
                                hbl_cha_d(po_a[sk][c][q], po_b[sk][c][q]));
                    fprintf(cr, "\n");
                    fprintf(cr, "%d,%d,%d,co,%d,%d", e->order_index, rep,
                            e->rung, sk, c);
                    for (int q = 0; q < 4; q++)
                        fprintf(cr, ",%llu", (unsigned long long)
                                hbl_cha_d(co_a[sk][c][q], co_b[sk][c][q]));
                    fprintf(cr, "\n");
                }
            fflush(cr);
        }
    }
    fprintf(lf, "valid=%d notes=%s\n", valid, notes);
    fflush(lf);

    if (threads_mode)
        printf("[n=%2d] rep%d total=%6.2f GiB/s (press %6.2f + probe %.3f) "
               "p25/p50/p75=%.0f/%.0f/%.0f p95=%.0f solo=%.0f x_frac=%.2f "
               "valid=%d%s\n",
               e->rung, rep, achieved_total, achieved, probe_gib_s,
               dc.p25, dc.p50, dc.p75, dc.p95, db.p50, x_ins_frac, valid,
               valid ? "" : " INVALID");
    else
    printf("[%s] rep%d target=%5.0f achieved=%6.1f cov=%.2f%% p50=%.1f "
           "p95=%.1f solo=%.1f/%.1f delta=%+.1f ns valid=%d%s%s\n",
           unpaced ? "unpaced" : "co", rep, target, achieved, cov * 100.0,
           dc.p50, dc.p95, db.p50, da.p50, delta, valid,
           valid ? "" : " INVALID", unpaced ? " (unpaced)" : "");
    fflush(stdout);

out:
    /* THE PRESSURE COUNTERS ARE PER CELL, so they close here and not with the
     * other handles in main().  N x 4 fds at the top rung; leaking a rung's
     * worth every cell would hit the process fd limit inside one run, and the
     * failure would look like "perf stopped working" rather than a leak. */
    if (e->press) { bw_core_pend_close(e->press); e->press = NULL; }
    utc_now(ended, sizeof(ended));
    return rc;
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

static const plat_opt_t HBL_OPTS[] = {
    { "host-socket",     PLAT_OPT_INT, 0, 0 },
    { "host-node",       PLAT_OPT_INT, 0, 0 },
    { "mem-node",        PLAT_OPT_INT, 0,
      "NUMA node the buffers come from; default = --host-node" },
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
      "CHA counter group for the co-window: "
      "occ|tor_drd|ingress|torq_remote|torq_wbq|tor_clflush|tor_rfo|"
      "tor_wbmtoi|tor_wcilf|tor_own|irq_own|cms_rx_ad|cms_rx_bl|"
      "cms_tx_h_ad|cms_tx_v_ad|cms_tx_h_bl|cms_tx_v_bl|cms_crd|"
      "rs_ipq|tor_cxl_ia|snoop|dir "
      "(the tor_own/irq_own and cms_* groups need --threads; snoop = "
      "SNOOP_RESP.LND / SNOOPS_SENT / OSB.BCST / HITME_LOOKUP, dir = "
      "DIR_LOOKUP.SNP / NO_SNP / DIR_UPDATE.HA / TOR -- ntw_nail ds 2026-09-05)" },
    { "prefetch",        PLAT_OPT_STR, 0,
      "on|off - HW prefetchers on this run's cores (default off; a sequential "
      "pressure stream measures the prefetcher otherwise)" },
    { "interf-group",    PLAT_OPT_STR, 0,
      "none|parked|unrel_rd|unrel_wr|ring_rd|ring_wr - a third party beside "
      "the victim (default none). ring_* touch the victim's OWN resident "
      "ring. parked starts the pool and never releases it: the threads spin "
      "and touch nothing, which holds the package at the same all-core turbo "
      "point the loaded conditions run at. none starts no pool at all, so it "
      "sits at a HIGHER clock and its latency is not comparable" },
    { "interf-cpus",     PLAT_OPT_STR, 0,
      "cpu list for the interferer pool, e.g. 41-48; required unless the "
      "group is none" },
    { "interf-target",   PLAT_OPT_DBL, 0, "interferer aggregate GiB/s" },
    { "interf-threads",  PLAT_OPT_INT, 0, "interferer pool size" },
    { "interf-bytes",    PLAT_OPT_STR, 0, "the unrel_* arena size" },
    { "interf-chunk-lines", PLAT_OPT_INT, 0,
      "lines per interferer thread per wave (default 256 = hi_interf's "
      "HI_CHUNK_LINES). The wave is the pacing unit, so this is the BURST "
      "size at a fixed rate; 16 smooths a 2 GiB/s pool to 8 KiB every 3.8 us, "
      "which an L1-resident (512-line) victim's p50 can see" },
    { "hit-vcore",       PLAT_OPT_STR, 0,
      "levels|xsnp - which victim-core event set --expect hit programs. "
      "levels (default) = L1/L2/L3 hit + L3 miss. xsnp = where an on-package "
      "load came from: HitM from another core's cache vs a plain L3 hit. The "
      "L3-miss slot is the same in both, so the gate is unaffected" },
    { "expect",          PLAT_OPT_STR, 0,
      "dram|hit - where the victim ring is meant to live (default dram). "
      "hit allows a sub-8-MiB ring and gates on the victim's retired-load "
      "level mix instead of on cas/hop" },
    { "pin-freq",        PLAT_OPT_INT, 0,
      "1 (default) = hold scaling_min = scaling_max = cpuinfo_max_freq on "
      "every cpu this run uses, restored at exit and on SIGINT/SIGTERM. "
      "0 leaves the governor dynamic, which is what every run before "
      "2026-08-20 did -- and what let schedutil halve the victim core's clock "
      "mid-run and move a whole cache-hit curve by the clock ratio" },
    /* APPENDED, NOT INSERTED.  main() binds this table by INDEX
     * (opts[2].dst = &cfg.mem_node), so a new entry anywhere but the end
     * silently rebinds every option after it. */
    { "pressure-dir",    PLAT_OPT_STR, 0,
      "what the pressure workers do: rd (default) | wr (full-line NT store) | "
      "wb (SELF-LOAD: seed a 64-line sub-batch dirty, MFENCE, flush it back, "
      "MFENCE -- the same operation --victim-op write times). wb's achieved "
      "GiB/s counts the FLUSHED lines only; an equal volume of RFO reads is "
      "on the media beside them" },
    { "victim-op",       PLAT_OPT_STR, 0,
      "what the victim times: read (dependent chase, default) | "
      "write (seed dirty, then CLFLUSH + MFENCE on one line)" },
    { "flush-insn",      PLAT_OPT_STR, 0,
      "the wb pressure kernel's flush step: clflush (default, what the probe "
      "itself issues) | clflushopt | clwb. clwb leaves the line in the cache "
      "so the next pass pays no RFO -- it is a DIFFERENT opcode and not a "
      "self-load; keep its runs in their own directory family" },
    { "ceiling-source",  PLAT_OPT_STR, 0,
      "free text (a run directory) naming the phase-0 measurement this run's "
      "rungs were spaced on. Recorded verbatim in the manifest" },
    /* ---- the THREAD LADDER (ds 2026-09-03 host-selfload-threads) ------- */
    { "threads",         PLAT_OPT_STR, 0,
      "THE SELF-LOAD LADDER: a list of PRESSURE THREAD COUNTS, e.g. "
      "0,1,2,3,4,6,8,10,12,16,20,24,31. Mutually exclusive with --targets. "
      "There is no pacer: N threads run flat out and the rung's bandwidth is "
      "whatever they deliver. The probe runs the SAME kernel --pressure-dir "
      "names, one line at a time, with every line on one CHA -- so the CHA's "
      "counters minus a matched no-probe window are the probe's OWN wait at "
      "every rung, not only at the parked one" },
    { "probe-cha",       PLAT_OPT_STR, 0,
      "auto (default) = the CHA the probe window's first line hammers to; a "
      "number solves the family for that slice instead. Threads mode only" },
    { "ceiling-gib-s",   PLAT_OPT_DBL, 0,
      "the phase-0 achieved_total at the TOP rung, GiB/s. Arms the second "
      "half of gate G-press: the top rung of this run must deliver at least "
      "90 % of it, or the pressure quietly under-ran and the whole curve is "
      "compressed. 0 (default) leaves it unarmed and the cell says so" },
    { "map-in",          PLAT_OPT_STR, 0,
      "the measured PA->CHA table (log/addr_map/<run>/addr_map.txt). REQUIRED "
      "in threads mode: the probe's family is a coset of that table's kernel "
      "and there is no default that could be right. A table is valid only for "
      "the boot it was measured on" },
    /* ---- the QUEUE-CHAIN CENSUS (ds 2026-09-04) ------------------------
     * APPENDED, NOT INSERTED -- main() binds this table BY INDEX, so an entry
     * anywhere but the end silently rebinds every option after it. */
    { "m2m-set",         PLAT_OPT_STR, 0,
      "dir (default) | tracker | wr_posted | wr_nonposted | rxc_wpqcrd - "
      "which four events the home socket's M2M boxes program. `dir` is the "
      "fixed table every run before 2026-09-04 used, so leaving this alone "
      "changes nothing. The other four are the after-TOR half of the queue "
      "chain and their encodings come from perf's SPR JSON, not the guide" },
    { "upi-set",         PLAT_OPT_STR, 0,
      "none (default) | m3_rxc | m3_flq_ad | m3_flq_bl_wb | m3_flq_bl_ncb | "
      "upi_ll | m3_cms_home - the cross-socket segment. REFUSED unless "
      "--mem-node and --host-node are different sockets: on a same-socket row "
      "there is no link to time and the handles would read another row's "
      "traffic" },
    { "vcore-set",       PLAT_OPT_STR, 0,
      "offcore | store - the PROBE core's event set. Empty (default) keeps "
      "the inference the probe has always made. `store` is the streaming-"
      "store set: a COUNT plus two blocked-cycle witnesses, never a "
      "residency, because this part has no outstanding event for an NT store" },
    { "press-set",       PLAT_OPT_STR, 0,
      "none (default) | offcore | store - open the same core counters on the "
      "PRESSURE cores this rung released. `rd` pressure then has its own "
      "core-frame residency, which is a direct measurement of how long an "
      "average pressure request lives; `nt` pressure gets its fill-buffer and "
      "store-buffer full fractions" },
    { "point-names",     PLAT_OPT_STR, 0,
      "the runner's names for this run's rungs (\"parked,bottom,...\"), "
      "recorded verbatim in the manifest as `chain_points`. The probe does "
      "nothing else with it -- the rungs come from --threads" },
    { "probe-op-burst",  PLAT_OPT_FLAG, 0,
      "THE WC-BUFFER RECYCLING PROBE (ds 2026-09-04 s3 item 4). Instead of "
      "one line per fence, the probe issues k DISTINCT lines back to back "
      "with no fence between them, one MFENCE after the k-th, and times the "
      "whole burst with rdtscp. The knee in burst time against k gives the "
      "number of write-combining buffers; the slope past it gives how long "
      "one buffer lives. NT kernel only (--pressure-dir wr)" },
    { "burst-k",         PLAT_OPT_STR, 0,
      "\"1,2,4,8,...\" - the k values --probe-op-burst sweeps, one window "
      "each. REQUIRED with it. Leave headroom at both ends: a knee on the "
      "last k means the list was too short and the run must be repeated" },
    { "stripe-split",    PLAT_OPT_STR, 0,
      "fixed (default) = one --ws-per-core stripe per worker, released or "
      "not (rev 1); pool = ds 2026-09-03 rev 2: at every rung the whole "
      "pressure pool (--ws-per-core x workers) is re-split among the N "
      "released workers, so the rung's footprint is the pool whatever N is "
      "and a looping read cannot re-hit the LLC. --threads only" },
    /* ---- rsf_bwlat (ds 2026-09-05) -- APPENDED, indices 44.. ------------- */
    { "mem-kind",        PLAT_OPT_STR, 0,
      "dram (default) | hdm.  hdm accepts a CPU-less --mem-node and resolves "
      "the HOME socket from --bdf's PCIe numa_node instead of from the node" },
    { "bdf",             PLAT_OPT_STR, 0,
      "the CXL device, for --mem-kind hdm's home-socket lookup "
      "(default 0000:bd:00.1)" },
    { "press-node",      PLAT_OPT_INT, 0,
      "NUMA node whose cores run the PRESSURE (default = --host-node).  When "
      "it differs from --host-node the probe's socket needs a park pool: pass "
      "--interf-group parked --interf-cpus <its other cores>" },
    { "probe-kind",      PLAT_OPT_STR, 0,
      "follow (default: the probe runs --pressure-dir's kernel) | rd_ls (two "
      "AVX2 loads + LFENCE) | wr_rs (store; MFENCE; CLFLUSH; MFENCE -- three "
      "timestamps: t_rfo / t_wb / t_wr).  --threads only" },
    { "pool-cha",        PLAT_OPT_STR, 0,
      "none (default: contiguous stripes) | same | diff | spread.  same/diff: "
      "the pressure walks the lines of --pool-windows extra 1 GiB windows "
      "whose HOME CHA is X (same) or Y (diff); spread: the stripes, labelled "
      "as the hash-spread control" },
    { "diff-cha",        PLAT_OPT_STR, 0,
      "auto (default: X XOR 16) | N -- the diff arm's CHA Y" },
    { "pool-windows",    PLAT_OPT_INT, 0,
      "how many 1 GiB windows the --pool-cha pool is built from (default 8)" },
    /* ntw_nail (ds 2026-09-05 s3): the peer toucher */
    { "peer-touch",      PLAT_OPT_INT, 0,
      "cpu of a PEER thread on the OTHER socket that re-touches the probe's "
      "family in the press_only + co_run windows (-1 = none); needs --threads" },
    { "peer-mode",       PLAT_OPT_STR, 0,
      "hold (loads: the peer keeps a copy) | stale (loads + CLFLUSHOPT: the "
      "home's directory says A with no copy behind it)" },
    { "peer-depth",      PLAT_OPT_INT, 0,
      "loads in flight per peer batch, 1..16 (default 4)" },
    { "family-m",        PLAT_OPT_INT, 0,
      "clamp the probe's family to 2^m lines (0 = whole slice); the members "
      "kept are still all on CHA X (ntw_nail ds 2026-09-05 s4, arms D/E)" },
    { NULL, PLAT_OPT_INT, 0, 0 },
};

int main(int argc, char **argv)
{
    /* Declared at function scope: several REFUSED paths land on `out:`,
     * which writes finished_utc — a label can only use in-scope names. */
    char started_utc[64], finished_utc[64];
    cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.host_socket   = 1;
    cfg.host_node     = 1;
    cfg.mem_node      = -1;        /* resolved to host_node below */
    cfg.pressure_dir  = "rd";
    cfg.victim_op     = "read";
    cfg.flush_insn    = "clflush";
    cfg.ceiling_source = "";
    cfg.threads        = "";
    cfg.probe_cha_s    = "auto";
    cfg.map_in         = "";
    cfg.ceiling_gib_s  = 0.0;
    cfg.probe_cha_req  = -1;
    cfg.cha_tid_probe  = -1;
    cfg.ladder_mode    = HBL_LADDER_TARGET;
    cfg.vop            = HBL_VOP_CHASE;
    cfg.victim_cpu    = -1;
    cfg.targets       = "0,25,50,75,100,125,150,175,200,unpaced";
    cfg.chunk_bytes   = "256K";
    cfg.ws_per_core   = "128M";
    cfg.stripe_split  = "fixed";
    cfg.stripe_pool   = 0;
    cfg.ring_bytes    = "256M";
    cfg.hops          = 512;
    /* samples x hops x 64 B must cover the ring for the chase to stay DRAM
     * bound: 16000 x 256 x 64 = 262 MiB ~ the default 256 MiB ring.  Too few
     * samples => the union of visited lines stays LLC-resident and the
     * cas/hop witness flags it victim_shallow. */
    cfg.samples       = 16000;
    cfg.reps          = 3;
    cfg.window_s      = 2.0;
    cfg.warmup_s      = 2.0;
    cfg.ring_seed_cli = 0x20260814;
    cfg.pin_uncore    = 1;
    cfg.imc_witness   = "auto";
    cfg.cha_group     = "occ";
    cfg.prefetch      = "off";
    cfg.expect        = "dram";
    cfg.interf_group_s = "none";
    cfg.interf_cpus_s  = NULL;
    cfg.interf_target  = 2.0;
    cfg.interf_threads = 8;
    cfg.interf_bytes_s = "256M";
    cfg.interf_chunk_lines = 256;      /* = HI_CHUNK_LINES: behaviour unchanged */
    cfg.hit_vcore      = "levels";
    cfg.pin_freq       = 1;
    /* The queue-chain census's options.  Every default is the behaviour the
     * probe already had, so an argv that names none of them produces a
     * schema-9-identical row apart from the version number. */
    cfg.m2m_set        = "dir";
    cfg.m2m_sid        = 0;
    cfg.upi_set        = "none";
    cfg.peer_cpu       = -1;
    cfg.peer_mode_s    = "none";
    cfg.peer_mode      = HBL_PEER_NONE;
    cfg.peer_depth     = 4;
    cfg.family_m       = 0;
    cfg.upi_sid        = -1;
    cfg.vcore_set      = "";
    cfg.press_set      = "none";
    cfg.press_sid      = -1;
    cfg.point_names    = "";
    cfg.probe_burst    = 0;
    cfg.burst_k_s      = "";
    /* rsf_bwlat (ds 2026-09-05): every default = the probe's old behaviour. */
    cfg.mem_kind       = "dram";  cfg.mem_hdm = 0;
    cfg.bdf            = "0000:bd:00.1";
    cfg.home_socket    = -1;
    cfg.press_node     = -1;
    cfg.probe_kind_s   = "follow"; cfg.probe_kind = HBL_PK_FOLLOW;
    cfg.pool_cha_s     = "none";   cfg.pool_cha = HBL_POOL_NONE;
    cfg.diff_cha_s     = "auto";   cfg.diff_cha_req = -1;
    cfg.pool_windows   = 8;

    plat_opt_t opts[sizeof(HBL_OPTS) / sizeof(HBL_OPTS[0])];
    memcpy(opts, HBL_OPTS, sizeof(opts));
    opts[0].dst  = &cfg.host_socket;
    opts[1].dst  = &cfg.host_node;
    opts[2].dst  = &cfg.mem_node;
    opts[3].dst  = &cfg.victim_cpu;
    opts[4].dst  = &cfg.pressure_cpus;
    opts[5].dst  = &cfg.targets;
    opts[6].dst  = &cfg.chunk_bytes;
    opts[7].dst  = &cfg.ws_per_core;
    opts[8].dst  = &cfg.ring_bytes;
    opts[9].dst  = &cfg.hops;
    opts[10].dst = &cfg.samples;
    opts[11].dst = &cfg.reps;
    opts[12].dst = &cfg.window_s;
    opts[13].dst = &cfg.warmup_s;
    opts[14].dst = &cfg.ring_seed_cli;
    opts[15].dst = &cfg.pin_uncore;
    opts[16].dst = &cfg.imc_witness;
    opts[17].dst = &cfg.cha_group;
    opts[18].dst = &cfg.prefetch;
    opts[19].dst = &cfg.interf_group_s;
    opts[20].dst = &cfg.interf_cpus_s;
    opts[21].dst = &cfg.interf_target;
    opts[22].dst = &cfg.interf_threads;
    opts[23].dst = &cfg.interf_bytes_s;
    opts[24].dst = &cfg.interf_chunk_lines;
    opts[25].dst = &cfg.hit_vcore;
    opts[26].dst = &cfg.expect;
    opts[27].dst = &cfg.pin_freq;
    opts[28].dst = &cfg.pressure_dir;
    opts[29].dst = &cfg.victim_op;
    opts[30].dst = &cfg.flush_insn;
    opts[31].dst = &cfg.ceiling_source;
    opts[32].dst = &cfg.threads;
    opts[33].dst = &cfg.probe_cha_s;
    opts[34].dst = &cfg.ceiling_gib_s;
    opts[35].dst = &cfg.map_in;
    /* ds 2026-09-04.  Indices 36.. -- appended, never inserted. */
    opts[36].dst = &cfg.m2m_set;
    opts[37].dst = &cfg.upi_set;
    opts[38].dst = &cfg.vcore_set;
    opts[39].dst = &cfg.press_set;
    opts[40].dst = &cfg.point_names;
    opts[41].dst = &cfg.probe_burst;
    opts[42].dst = &cfg.burst_k_s;
    opts[43].dst = &cfg.stripe_split;
    /* ds 2026-09-05 (rsf_bwlat).  Indices 44.. -- appended, never inserted. */
    opts[44].dst = &cfg.mem_kind;
    opts[45].dst = &cfg.bdf;
    opts[46].dst = &cfg.press_node;
    opts[47].dst = &cfg.probe_kind_s;
    opts[48].dst = &cfg.pool_cha_s;
    opts[49].dst = &cfg.diff_cha_s;
    opts[50].dst = &cfg.pool_windows;
    opts[51].dst = &cfg.peer_cpu;
    opts[52].dst = &cfg.peer_mode_s;
    opts[53].dst = &cfg.peer_depth;
    opts[54].dst = &cfg.family_m;

    static const plat_pre_cfg_t PRE = {
        .need_root      = 1,    /* bw_alloc pagemap + msr devices            */
        .need_msr       = 1,    /* uncore pin 0x620, CHA sampler, PMON freeze */
        .need_bar       = 0,    /* host-only: no FPGA in this experiment     */
        .unfreeze_pmon  = 1,    /* clear a leaked global PMON freeze         */
    };
    exp_ctx_t *ctx = exp_init(argc, argv, "host_bw_lat_probe",
                              "host DRAM bw-lat knee queue probe "
                              "(plan: doc/specs/2026-08-14-host-bw-lat-knee-queue-plan.zh.md)",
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
    /* ---- --stripe-split (ds rev 2) ------------------------------------- */
    if (!strcmp(cfg.stripe_split, "fixed"))     cfg.stripe_pool = 0;
    else if (!strcmp(cfg.stripe_split, "pool")) cfg.stripe_pool = 1;
    else {
        fprintf(stderr, "REFUSED: --stripe-split must be fixed or pool "
                "(got %s)\n", cfg.stripe_split);
        goto out;
    }
    if (cfg.stripe_pool && !(cfg.threads && cfg.threads[0])) {
        fprintf(stderr, "REFUSED: --stripe-split pool is a thread-ladder "
                "shape (the pool is re-split per rung); --targets has no "
                "rung to split for. Pass --threads.\n");
        goto out;
    }
    int interf_is_ring = 0, interf_parked = 0;
    cfg.interf_group = parse_interf_group(cfg.interf_group_s, &interf_is_ring,
                                          &interf_parked);
    if ((int)cfg.interf_group < 0) {
        fprintf(stderr, "REFUSED: --interf-group must be none|parked|"
                "unrel_rd|unrel_wr|ring_rd|ring_wr\n");
        goto out;
    }
    if (interf_parked) cfg.interf_target = 0.0;   /* the whole point of it */
    cfg.interf_bytes = parse_size(cfg.interf_bytes_s);
    if (cfg.interf_group != HI_G_NONE) {
        if (!cfg.interf_cpus_s) {
            fprintf(stderr, "REFUSED: --interf-group %s needs --interf-cpus\n",
                    cfg.interf_group_s);
            goto out;
        }
        cfg.nicpu = parse_cpulist(cfg.interf_cpus_s, cfg.icpu, HBL_MAX_PAIRS);
        if (cfg.nicpu < cfg.interf_threads) {
            fprintf(stderr, "REFUSED: --interf-cpus gives %d cpus, "
                    "--interf-threads is %d\n", cfg.nicpu, cfg.interf_threads);
            goto out;
        }
        /* A parked pool would write a `none` cell under another group's
         * label -- the same trap device_bw_lat_probe refuses. `parked` is
         * the supported way to ask for it, and says so in the CSV. */
        if (cfg.interf_target == 0.0 && !interf_parked) {
            fprintf(stderr, "REFUSED: --interf-target 0 parks the pool; use "
                    "--interf-group parked (pool up, never released) or "
                    "--interf-group none (no pool) instead\n");
            goto out;
        }
        if (cfg.interf_chunk_lines < 1 || cfg.interf_chunk_lines > 4096) {
            fprintf(stderr, "REFUSED: --interf-chunk-lines must be 1..4096 "
                    "(got %d)\n", cfg.interf_chunk_lines);
            goto out;
        }
    }
    if (!strcmp(cfg.expect, "hit"))       cfg.expect_hit = 1;
    else if (!strcmp(cfg.expect, "dram"))  cfg.expect_hit = 0;
    else {
        fprintf(stderr, "REFUSED: --expect must be dram or hit\n");
        goto out;
    }
    if (strcmp(cfg.hit_vcore, "levels") && strcmp(cfg.hit_vcore, "xsnp")) {
        fprintf(stderr, "REFUSED: --hit-vcore must be levels or xsnp\n");
        goto out;
    }
    uint64_t ring_slots = cfg.ring_b / 8;
    /* The permutation needs n = 2^k either way.  The 8 MiB floor is a
     * path2 requirement -- below it the chase stops being DRAM-bound -- so
     * --expect hit lowers it instead of removing it. */
    uint64_t ring_min = cfg.expect_hit ? HBL_HIT_RING_MIN : (8ULL << 20);
    if (cfg.ring_b < ring_min || (ring_slots & (ring_slots - 1)) != 0) {
        fprintf(stderr, "REFUSED: ring-bytes must be a power-of-two >= %llu KiB "
                "under --expect %s (the chase permutation needs n = 2^k "
                "slots)\n", (unsigned long long)(ring_min >> 10), cfg.expect);
        goto out;
    }
    /* ---- WHICH LADDER (ds 2026-09-03 host-selfload-threads s0) ---------- */
    if (cfg.threads && cfg.threads[0]) {
        cfg.ladder_mode = HBL_LADDER_THREADS;
        /* --targets has a DEFAULT, so "was it given" cannot be read off cfg.
         * A run that passed both would have two x axes and one CSV column to
         * put them in; refuse rather than pick. */
        for (int i = 1; i < argc; i++)
            if (!strcmp(argv[i], "--targets") ||
                !strncmp(argv[i], "--targets=", 10)) {
                fprintf(stderr, "REFUSED: --threads and --targets are two "
                        "different x axes; pass one\n");
                goto out;
            }
        cfg.nrungs = 0;
        for (const char *q = cfg.threads; *q; ) {
            char *end = NULL;
            long v = strtol(q, &end, 10);
            if (end == q) break;
            if (v < 0 || v > HBL_MAX_PAIRS) {
                fprintf(stderr, "REFUSED: --threads rung %ld out of range\n", v);
                goto out;
            }
            if (cfg.nrungs >= HBL_MAX_RUNGS) {
                fprintf(stderr, "REFUSED: --threads has more than %d rungs\n",
                        HBL_MAX_RUNGS);
                goto out;
            }
            cfg.rung_list[cfg.nrungs++] = (int)v;
            q = end;
            while (*q == ',' || *q == ' ') q++;
        }
        if (cfg.nrungs <= 0) {
            fprintf(stderr, "REFUSED: cannot parse --threads\n");
            goto out;
        }
        /* The probe's operation follows --pressure-dir, but --pressure-dir is
         * resolved further down; the assignment lives there, next to it. */
        if (cfg.expect_hit) {
            fprintf(stderr, "REFUSED: --expect hit is a cache-resident chase; "
                    "the thread ladder's probe is DRAM-bound by construction "
                    "(its family is 8x a slice + an L2)\n");
            goto out;
        }
        if (!cfg.map_in || !cfg.map_in[0]) {
            fprintf(stderr, "REFUSED: --threads needs --map-in <addr_map.txt> "
                    "(the family is a coset of that table's kernel)\n");
            goto out;
        }
        /* The ring_* interferer groups aim at the CHASE RING, which this
         * mode does not use -- they would busy eight cores against 8 MiB of
         * dead memory and be recorded as if they had touched the probe.
         * `parked` is legal and useful (it holds the package at one turbo
         * point); `none` is the default. */
        if (cfg.interf_group != HI_G_NONE && !interf_parked) {
            fprintf(stderr, "REFUSED: --interf-group %s aims at the chase "
                    "ring, which --threads does not use. Use none (default) "
                    "or parked.\n", cfg.interf_group_s);
            goto out;
        }
        if (!strcmp(cfg.probe_cha_s, "auto")) cfg.probe_cha_req = -1;
        else {
            char *end = NULL;
            long v = strtol(cfg.probe_cha_s, &end, 10);
            if (end == cfg.probe_cha_s || v < 0 || v >= PLAT_CHA_SAMPLER_MAX_CHA) {
                fprintf(stderr, "REFUSED: --probe-cha %s (auto|0..%d)\n",
                        cfg.probe_cha_s, PLAT_CHA_SAMPLER_MAX_CHA - 1);
                goto out;
            }
            cfg.probe_cha_req = (int)v;
        }
        /* The chase ring is DEAD in this mode -- the probe walks the family
         * inside its own 1 GiB window.  Shrink it to the legal floor so the
         * run does not reserve a quarter gigabyte of hugepages it never
         * touches, and say so rather than leaving --ring-bytes looking
         * meaningful in the manifest. */
        cfg.ring_b = 8ULL << 20;
        cfg.ring_bytes = "8M (unused: the thread ladder walks its own window)";
        ring_slots = cfg.ring_b / 8;
        /* --samples is a FLOOR here, not a cap: the probe is one more thread
         * of the stream and runs the whole window (ds s3.3). */
        cfg.ntargets = 0;
    } else {
        cfg.ntargets = parse_targets(cfg.targets, cfg.target_list,
                                     HBL_MAX_TARGETS);
        if (cfg.ntargets <= 0) {
            fprintf(stderr, "REFUSED: cannot parse --targets\n");
            goto out;
        }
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
    /* --mem-node defaults to --host-node, which reproduces every run taken
     * before 2026-08-17 byte for byte. A different value is the cross-socket
     * row: cores here, memory there. */
    if (cfg.mem_node < 0) cfg.mem_node = cfg.host_node;
    if      (!strcmp(cfg.pressure_dir, "rd")) cfg.press_kind = HBL_PRESS_RD;
    else if (!strcmp(cfg.pressure_dir, "wr")) cfg.press_kind = HBL_PRESS_NT;
    else if (!strcmp(cfg.pressure_dir, "wb")) cfg.press_kind = HBL_PRESS_WB;
    else if (!strcmp(cfg.pressure_dir, "st")) cfg.press_kind = HBL_PRESS_ST;
    else {
        fprintf(stderr, "REFUSED: --pressure-dir %s (rd|wr|wb|st)\n",
                cfg.pressure_dir);
        goto out;
    }
    cfg.press_wr = (cfg.press_kind != HBL_PRESS_RD);
    if      (!strcmp(cfg.flush_insn, "clflush"))    cfg.flush_kind = HBL_FLUSH_CLFLUSH;
    else if (!strcmp(cfg.flush_insn, "clflushopt")) cfg.flush_kind = HBL_FLUSH_CLFLUSHOPT;
    else if (!strcmp(cfg.flush_insn, "clwb"))       cfg.flush_kind = HBL_FLUSH_CLWB;
    else {
        fprintf(stderr, "REFUSED: --flush-insn %s (clflush|clflushopt|clwb)\n",
                cfg.flush_insn);
        goto out;
    }
    if (cfg.press_kind != HBL_PRESS_WB && cfg.flush_kind != HBL_FLUSH_CLFLUSH) {
        /* --flush-insn only describes the wb kernel's flush step.  Accepting
         * it silently on a rd/wr run would put a value in the manifest that
         * nothing in the run obeyed. */
        fprintf(stderr, "REFUSED: --flush-insn %s needs --pressure-dir wb\n",
                cfg.flush_insn);
        goto out;
    }
    if (cfg.press_kind == HBL_PRESS_WB) {
        hi_flush_init();
        if (cfg.flush_kind == HBL_FLUSH_CLFLUSHOPT && !hi_flush_opt) {
            fprintf(stderr, "REFUSED: --flush-insn clflushopt but "
                    "CPUID.(7,0):EBX[23] is clear on this part\n");
            goto out;
        }
    }
    if      (!strcmp(cfg.victim_op, "read"))  cfg.vic_wr = 0;
    else if (!strcmp(cfg.victim_op, "write")) cfg.vic_wr = 1;
    else {
        fprintf(stderr, "REFUSED: --victim-op %s (read|write)\n", cfg.victim_op);
        goto out;
    }
    /* THE PROBE IS THE PRESSURE (ds 2026-09-03 s3.2).  Its operation is not a
     * separate option in threads mode: it follows --pressure-dir, because a
     * probe that timed a different opcode from the load would be measuring
     * another experiment's request inside this one's queue.  --victim-op is
     * therefore ignored here, and the run says so rather than letting a stale
     * flag look meaningful. */
    if (cfg.ladder_mode == HBL_LADDER_THREADS) {
        cfg.vop = cfg.press_kind == HBL_PRESS_RD ? HBL_VOP_RD
                : cfg.press_kind == HBL_PRESS_NT ? HBL_VOP_NT : HBL_VOP_WB;
        cfg.vic_wr = (cfg.vop != HBL_VOP_RD);
        cfg.victim_op = cfg.vop == HBL_VOP_RD ? "rd(threads)"
                      : cfg.vop == HBL_VOP_NT ? "nt(threads)" : "wb(threads)";
    } else {
        cfg.vop = cfg.vic_wr ? HBL_VOP_WB_OLD : HBL_VOP_CHASE;
    }
    if (cfg.vic_wr && !strcmp(cfg.expect, "hit")) {
        /* --expect hit gates on the victim's RETIRED-LOAD level mix, and the
         * write victim retires no load at all -- the gate would refuse every
         * cell for the wrong reason.  See the wr_saturation ds §5. */
        fprintf(stderr, "REFUSED: --victim-op write with --expect hit. The "
                "hit gate is a retired-LOAD mix and a writeback retires no "
                "load.\n");
        goto out;
    }
    if (cfg.vic_wr && cfg.hops != 1) {
        /* Not a preference: one write sample IS one line, so a hop divisor
         * would divide a whole-op latency by 512. */
        printf("[victim] --victim-op write forces --hops 1 (was %d): one "
               "sample is one line, there is no chain to divide by\n",
               cfg.hops);
        cfg.hops = 1;
    }
    if      (strcmp(cfg.cha_group, "occ") == 0)     cfg.cha_gid = BW_PMON_OCC;
    else if (strcmp(cfg.cha_group, "tor_drd") == 0) cfg.cha_gid = BW_PMON_TOR_DRD;
    else if (strcmp(cfg.cha_group, "ingress") == 0) cfg.cha_gid = BW_PMON_INGRESS;
    /* The HOME-side pass (E2).  A remote read arrives at the home CHA on the
     * RRQ ingress queue, not IRQ, and TOR_INSERTS.IA cannot see it at all --
     * see doc/opened_issues/home_cha_rrq_class.  Read this group's slot 0/1
     * pair from the *_home CSV columns, not from tor_occupancy. */
    else if (strcmp(cfg.cha_group, "torq_remote") == 0)
        cfg.cha_gid = BW_PMON_TORQ_REMOTE;
    /* The WRITE-side home window (E8): a remote write arrives at the home CHA
     * on the WBQ, so `torq_remote`'s RRQ occupancy times the wrong queue. */
    else if (strcmp(cfg.cha_group, "torq_wbq") == 0)
        cfg.cha_gid = BW_PMON_TORQ_WBQ;
    /* The two CLASS windows the write self-load needs (ds 2026-09-03 s5.1).
     * `tor_clflush` times the writeback class -- the probe's own opcode --
     * and `tor_rfo` the seed's read; they are reported SEPARATELY and never
     * summed, because one line pays one of each and they are two TOR
     * entries, not two halves of one. */
    else if (strcmp(cfg.cha_group, "tor_clflush") == 0)
        cfg.cha_gid = BW_PMON_TOR_CLFLUSH;
    else if (strcmp(cfg.cha_group, "tor_rfo") == 0)
        cfg.cha_gid = BW_PMON_TOR_RFO;
    else if (strcmp(cfg.cha_group, "tor_wbmtoi") == 0)
        cfg.cha_gid = BW_PMON_TOR_WBMTOI;
    /* The thread ladder's three (ds 2026-09-03 s4.2).  `tor_wcilf` is the NT
     * kernel's class window -- the third of one-class-per-kernel beside
     * tor_drd and tor_clflush.  `tor_own` / `irq_own` are the same TOR and
     * ingress pairs under FILTER0.tid = the probe core: a SECOND, independent
     * algorithm for the probe's own residency, so the X-minus-control
     * difference has something to be checked against. */
    else if (strcmp(cfg.cha_group, "tor_wcilf") == 0)
        cfg.cha_gid = BW_PMON_TOR_WCILF;
    else if (strcmp(cfg.cha_group, "tor_own") == 0)
        cfg.cha_gid = BW_PMON_TOR_OWN;
    else if (strcmp(cfg.cha_group, "irq_own") == 0)
        cfg.cha_gid = BW_PMON_IRQ_OWN;
    /* The QUEUE-CHAIN CENSUS's seven mesh windows (ds 2026-09-04 s5.1 rows
     * 2-6 and 8').  Five of them are the existing sfb_cms_* groups reached
     * under chain vocabulary -- the census walks a chain and names its
     * segments by position, not by which experiment first programmed them --
     * and the two BL egress pairs are new (bw_pmon.c).  All seven are CMS
     * events programmed in the CHA box, so the per-CHA snapshot (X against
     * the control tiles) and the socket sum both apply unchanged.
     * THE CSV RECORDS THE NAME THE USER GAVE, not the sfb_* spelling: the
     * reducer dispatches each chain segment on `cha_group`, and a run that
     * said cms_tx_h_bl must not come back labelled sfb_cms_tx_h. */
    else if (strcmp(cfg.cha_group, "cms_rx_ad") == 0)
        cfg.cha_gid = BW_PMON_SFB_CMS_RX_AD;
    else if (strcmp(cfg.cha_group, "cms_rx_bl") == 0)
        cfg.cha_gid = BW_PMON_SFB_CMS_RX_BL;
    else if (strcmp(cfg.cha_group, "cms_tx_h_ad") == 0)
        cfg.cha_gid = BW_PMON_SFB_CMS_TX_H;
    else if (strcmp(cfg.cha_group, "cms_tx_v_ad") == 0)
        cfg.cha_gid = BW_PMON_SFB_CMS_TX_V;
    else if (strcmp(cfg.cha_group, "cms_tx_h_bl") == 0)
        cfg.cha_gid = BW_PMON_CMS_TX_H_BL;
    else if (strcmp(cfg.cha_group, "cms_tx_v_bl") == 0)
        cfg.cha_gid = BW_PMON_CMS_TX_V_BL;
    else if (strcmp(cfg.cha_group, "cms_crd") == 0)
        cfg.cha_gid = BW_PMON_SFB_CMS_CRD;
    /* rsf_bwlat (ds 2026-09-05 s5.1): the requester socket's snoop queue and
     * the CXL_MEM_ACC A/B.  Both are read per SOCKET (the sock0_s / sock1_s
     * column blocks). */
    else if (strcmp(cfg.cha_group, "rs_ipq") == 0)
        cfg.cha_gid = BW_PMON_RS_IPQ;
    else if (strcmp(cfg.cha_group, "tor_cxl_ia") == 0)
        cfg.cha_gid = BW_PMON_TOR_CXL_IA;
    /* ntw_nail (ds 2026-09-05 s5): the snoop the home sends and the
     * directory it reads, per op, at CHA X and at the home CHA X.  Neither
     * group has an occupancy in slot 0, so the residency this file derives
     * from slots 0/1 is meaningless for them and the reducer never reads it. */
    else if (strcmp(cfg.cha_group, "snoop") == 0)
        cfg.cha_gid = BW_PMON_SNOOP;
    else if (strcmp(cfg.cha_group, "dir") == 0)
        cfg.cha_gid = BW_PMON_DIR;
    else {
        fprintf(stderr,
                "REFUSED: --cha-group %s "
                "(occ|tor_drd|ingress|torq_remote|torq_wbq|tor_clflush|"
                "tor_rfo|tor_wbmtoi|tor_wcilf|tor_own|irq_own|"
                "cms_rx_ad|cms_rx_bl|cms_tx_h_ad|cms_tx_v_ad|cms_tx_h_bl|"
                "cms_tx_v_bl|cms_crd|rs_ipq|tor_cxl_ia)\n",
                cfg.cha_group);
        goto out;
    }
    /* A CMS group is a MESH-STOP census: its answer is the 32-tile picture,
     * and the only thing that turns that into one requester's wait is the
     * CHA X difference, which needs a probe pinned on one CHA.  That is what
     * --threads has and --targets does not.  Same shape as the tid refusal
     * below, and refused for the same reason: the run would produce a
     * plausible number for a question it cannot answer. */
    if (bw_pmon_sfb_is_census(cfg.cha_gid) &&
        cfg.ladder_mode != HBL_LADDER_THREADS) {
        fprintf(stderr, "REFUSED: --cha-group %s is a CMS mesh-stop census "
                "and only means anything with --threads\n", cfg.cha_group);
        goto out;
    }
    /* A tid'd group filters EVERY counter of EVERY box to one core, so it is
     * only meaningful when there is a probe core to aim at -- which is what
     * the thread ladder has and the paced ladder does not. */
    if (bw_pmon_sfb_tid_role(cfg.cha_gid) != BW_PMON_TID_NONE &&
        cfg.ladder_mode != HBL_LADDER_THREADS) {
        fprintf(stderr, "REFUSED: --cha-group %s is FILTER0.tid-filtered and "
                "only means anything with --threads\n", cfg.cha_group);
        goto out;
    }

    /* ---- the QUEUE-CHAIN CENSUS's four sets (ds 2026-09-04 s5.1) -------- */
    cfg.m2m_sid = -1;
    for (int i = 0; i < HBL_NM2M_SETS; i++)
        if (strcmp(cfg.m2m_set, HBL_M2M_SETS[i].name) == 0) cfg.m2m_sid = i;
    if (cfg.m2m_sid < 0) {
        fprintf(stderr, "REFUSED: --m2m-set %s (", cfg.m2m_set);
        for (int i = 0; i < HBL_NM2M_SETS; i++)
            fprintf(stderr, "%s%s", i ? "|" : "", HBL_M2M_SETS[i].name);
        fprintf(stderr, ")\n");
        goto out;
    }
    cfg.upi_sid = -1;
    /* ---- the peer toucher (ntw_nail ds 2026-09-05 s3 / s9) -------------- */
    if (cfg.peer_cpu >= 0) {
        if      (!strcmp(cfg.peer_mode_s, "hold"))  cfg.peer_mode = HBL_PEER_HOLD;
        else if (!strcmp(cfg.peer_mode_s, "stale")) cfg.peer_mode = HBL_PEER_STALE;
        else {
            fprintf(stderr, "REFUSED: --peer-touch needs --peer-mode hold|stale "
                    "(got %s)\n", cfg.peer_mode_s);
            goto out;
        }
        if (cfg.peer_depth < 1 || cfg.peer_depth > HBL_PEER_MAX_DEPTH) {
            fprintf(stderr, "REFUSED: --peer-depth %d (1..%d)\n",
                    cfg.peer_depth, HBL_PEER_MAX_DEPTH);
            goto out;
        }
        if (!(cfg.threads && cfg.threads[0])) {
            fprintf(stderr, "REFUSED: --peer-touch needs the thread ladder "
                    "(--threads), whose windows it runs in\n");
            goto out;
        }
        /* Never cpu 0 (the OS's, and the other campaigns' pin), and never on
         * the probe's own node -- the peer is defined as the OTHER socket. */
        if (cfg.peer_cpu == 0) {
            fprintf(stderr, "REFUSED: --peer-touch 0 -- cpu 0 belongs to the OS\n");
            goto out;
        }
    } else if (strcmp(cfg.peer_mode_s, "none") != 0) {
        fprintf(stderr, "REFUSED: --peer-mode without --peer-touch\n");
        goto out;
    }
    if (strcmp(cfg.upi_set, "none") != 0) {
        for (int i = 0; i < HBL_NUPI_SETS; i++)
            if (strcmp(cfg.upi_set, HBL_UPI_SETS[i].name) == 0) cfg.upi_sid = i;
        if (cfg.upi_sid < 0) {
            fprintf(stderr, "REFUSED: --upi-set %s (none", cfg.upi_set);
            for (int i = 0; i < HBL_NUPI_SETS; i++)
                fprintf(stderr, "|%s", HBL_UPI_SETS[i].name);
            fprintf(stderr, ")\n");
            goto out;
        }
        /* P4 ONLY.  On a same-socket row nothing this run does crosses the
         * link, so every count these handles return belongs to somebody
         * else's traffic -- and a number that looks like a queue depth is
         * worse than an empty column. */
        /* Judged below, once the HOME socket is resolved (rsf_bwlat: under
         * --mem-kind hdm the home is the device's socket, not --mem-node). */
    }
    /* --vcore-set: an EXPLICIT override of the inference made further down
     * beside bw_vcore_open_set().  Empty keeps the inference, so every argv
     * written before 2026-09-04 selects the same set it always did. */
    if (cfg.vcore_set[0] && strcmp(cfg.vcore_set, "offcore") != 0
                         && strcmp(cfg.vcore_set, "store") != 0) {
        fprintf(stderr, "REFUSED: --vcore-set %s (offcore|store)\n",
                cfg.vcore_set);
        goto out;
    }
    cfg.press_sid = -1;
    if (strcmp(cfg.press_set, "offcore") == 0)    cfg.press_sid = BW_VCORE_SET_OFFCORE;
    else if (strcmp(cfg.press_set, "store") == 0) cfg.press_sid = BW_VCORE_SET_STORE;
    /* rsf_bwlat (ds 2026-09-05 s5.2 G-reach-rd): the pressure threads' own
     * retired-load level mix, summed -- slot 3 is L3_MISS per line. */
    else if (strcmp(cfg.press_set, "levels") == 0) cfg.press_sid = BW_VCORE_SET_LEVELS;
    else if (strcmp(cfg.press_set, "none") != 0) {
        fprintf(stderr, "REFUSED: --press-set %s (none|offcore|store|levels)\n",
                cfg.press_set);
        goto out;
    }
    /* The pressure cores are only a defined set of cores in threads mode --
     * the paced ladder re-releases them per target and the "N cores this
     * rung" the counters would describe does not exist there. */
    if (cfg.press_sid >= 0 && cfg.ladder_mode != HBL_LADDER_THREADS) {
        fprintf(stderr, "REFUSED: --press-set %s needs --threads (the paced "
                "ladder has no fixed set of released cores)\n", cfg.press_set);
        goto out;
    }
    /* ---- the burst probe (ds 2026-09-04 s3 item 4) ---------------------- */
    if (cfg.probe_burst) {
        if (cfg.ladder_mode != HBL_LADDER_THREADS) {
            fprintf(stderr, "REFUSED: --probe-op-burst needs --threads\n");
            goto out;
        }
        /* NT KERNEL ONLY.  The burst's whole mechanism is the write-combining
         * buffer, which a read never allocates and a CLFLUSH writeback does
         * not queue in.  Running it on another kernel would time k dependent
         * loads and call the result a buffer count. */
        if (strcmp(cfg.pressure_dir, "wr") != 0) {
            fprintf(stderr, "REFUSED: --probe-op-burst is the write-combining "
                    "buffer probe and needs --pressure-dir wr (got %s)\n",
                    cfg.pressure_dir);
            goto out;
        }
        cfg.nburst_k = hbl_parse_int_list(cfg.burst_k_s, cfg.burst_k,
                                          HBL_MAX_BURST_K);
        if (cfg.nburst_k <= 0) {
            fprintf(stderr, "REFUSED: --probe-op-burst needs --burst-k "
                    "\"1,2,4,...\" (got \"%s\")\n", cfg.burst_k_s);
            goto out;
        }
        for (int i = 0; i < cfg.nburst_k; i++)
            if (cfg.burst_k[i] < 1 || cfg.burst_k[i] > HBL_BURST_K_MAX) {
                fprintf(stderr, "REFUSED: --burst-k %d out of range 1..%d\n",
                        cfg.burst_k[i], HBL_BURST_K_MAX);
                goto out;
            }
    } else if (cfg.burst_k_s[0]) {
        fprintf(stderr, "REFUSED: --burst-k without --probe-op-burst\n");
        goto out;
    }
    /* ---- rsf_bwlat (ds 2026-09-05 s3.2): which memory, whose home ------- */
    if      (!strcmp(cfg.mem_kind, "dram")) cfg.mem_hdm = 0;
    else if (!strcmp(cfg.mem_kind, "hdm"))  cfg.mem_hdm = 1;
    else {
        fprintf(stderr, "REFUSED: --mem-kind %s (dram|hdm)\n", cfg.mem_kind);
        goto out;
    }
    if (!cfg.mem_hdm && cfg.mem_node > 1) {
        fprintf(stderr, "REFUSED: --mem-node %d is not a DRAM node. Pass "
                "--mem-kind hdm for device memory (ds 2026-09-05 s3.2); the "
                "paced HDM probe is host_hdm_bw_lat_probe.\n", cfg.mem_node);
        goto out;
    }
    /* THE HOME SOCKET.  node == package holds for the two DRAM nodes on this
     * box; an HDM node has no cores, so its home is the socket the device
     * hangs off -- read from the device, never assumed. */
    if (cfg.mem_hdm) {
        cfg.home_socket = hbl_pci_numa_node(cfg.bdf);
        if (cfg.home_socket < 0 ||
            cfg.home_socket >= PLAT_CHA_SAMPLER_MAX_SOCKETS) {
            fprintf(stderr, "REFUSED: cannot resolve the home socket of %s "
                    "(/sys/bus/pci/devices/%s/numa_node read %d)\n",
                    cfg.bdf, cfg.bdf, cfg.home_socket);
            goto out;
        }
    } else {
        cfg.home_socket = cfg.mem_node;
    }
    if (cfg.press_node < 0) cfg.press_node = cfg.host_node;
    if      (!strcmp(cfg.probe_kind_s, "follow")) cfg.probe_kind = HBL_PK_FOLLOW;
    else if (!strcmp(cfg.probe_kind_s, "rd_ls"))  cfg.probe_kind = HBL_PK_RD_LS;
    else if (!strcmp(cfg.probe_kind_s, "wr_rs"))  cfg.probe_kind = HBL_PK_WR_RS;
    else {
        fprintf(stderr, "REFUSED: --probe-kind %s (follow|rd_ls|wr_rs)\n",
                cfg.probe_kind_s);
        goto out;
    }
    if      (!strcmp(cfg.pool_cha_s, "none"))   cfg.pool_cha = HBL_POOL_NONE;
    else if (!strcmp(cfg.pool_cha_s, "same"))   cfg.pool_cha = HBL_POOL_SAME;
    else if (!strcmp(cfg.pool_cha_s, "diff"))   cfg.pool_cha = HBL_POOL_DIFF;
    else if (!strcmp(cfg.pool_cha_s, "spread")) cfg.pool_cha = HBL_POOL_SPREAD;
    else {
        fprintf(stderr, "REFUSED: --pool-cha %s (none|same|diff|spread)\n",
                cfg.pool_cha_s);
        goto out;
    }
    if ((cfg.probe_kind != HBL_PK_FOLLOW || cfg.pool_cha != HBL_POOL_NONE ||
         cfg.press_node != cfg.host_node || cfg.mem_hdm)
        && cfg.ladder_mode != HBL_LADDER_THREADS) {
        fprintf(stderr, "REFUSED: --probe-kind / --pool-cha / --press-node / "
                "--mem-kind hdm are thread-ladder shapes; pass --threads\n");
        goto out;
    }
    /* THE PROBE KIND OVERRIDES THE SELF-LOAD RULE (ds 2026-09-05 s3.4.3): a
     * MODULE figure pins the probe independently of the pressure -- the object
     * is one structure under two kinds of load, and only the diagonal lines
     * are self-load.  Resolved HERE, after --probe-kind is parsed: the first
     * live wr_rs run of 2026-09-05 ran the wb kernel because this sat above
     * the parser. */
    if (cfg.probe_kind == HBL_PK_RD_LS) {
        cfg.vop = HBL_VOP_RD; cfg.vic_wr = 0;
        cfg.victim_op = "rd_ls(probe-kind)";
    } else if (cfg.probe_kind == HBL_PK_WR_RS) {
        cfg.vop = HBL_VOP_WRRFO; cfg.vic_wr = 1;
        cfg.victim_op = "wr_rs(probe-kind)";
    }
    /* node == package for the two CPU nodes on this box, and no run ever
     * passed --host-socket different from --host-node; the RS write probe is
     * the first to move the cores to node 0, so the socket follows the node
     * (the requester-side per-CHA rows and the X' hammer read it). */
    if (cfg.host_node == 0 || cfg.host_node == 1) cfg.host_socket = cfg.host_node;
    if (strcmp(cfg.diff_cha_s, "auto") != 0) {
        char *end = NULL;
        long v = strtol(cfg.diff_cha_s, &end, 10);
        if (end == cfg.diff_cha_s || v < 0 || v >= PLAT_CHA_SAMPLER_MAX_CHA) {
            fprintf(stderr, "REFUSED: --diff-cha %s (auto|0..%d)\n",
                    cfg.diff_cha_s, PLAT_CHA_SAMPLER_MAX_CHA - 1);
            goto out;
        }
        cfg.diff_cha_req = (int)v;
    }
    if (cfg.pool_windows < 1 || cfg.pool_windows > HBL_POOL_MAX_WIN) {
        fprintf(stderr, "REFUSED: --pool-windows %d (1..%d)\n",
                cfg.pool_windows, HBL_POOL_MAX_WIN);
        goto out;
    }
    if ((cfg.pool_cha == HBL_POOL_SAME || cfg.pool_cha == HBL_POOL_DIFF)
        && !cfg.stripe_pool) {
        fprintf(stderr, "REFUSED: --pool-cha same|diff needs --stripe-split "
                "pool (the family is re-cut per rung)\n");
        goto out;
    }
    if ((cfg.pool_cha == HBL_POOL_SAME || cfg.pool_cha == HBL_POOL_DIFF)
        && cfg.flush_kind != HBL_FLUSH_CLFLUSH) {
        fprintf(stderr, "REFUSED: --pool-cha's family kernel flushes with "
                "CLFLUSH only (ds 2026-09-05 s3.4.1)\n");
        goto out;
    }
    if (cfg.upi_sid >= 0 && cfg.home_socket == cfg.host_socket) {
        /* P4 ONLY.  On a same-socket row nothing this run does crosses the
         * link, so every count these handles return belongs to somebody
         * else's traffic -- and a number that looks like a queue depth is
         * worse than an empty column. */
        fprintf(stderr, "REFUSED: --upi-set %s needs a cross-socket row "
                "(home socket %d == --host-socket %d: nothing crosses the "
                "link, so the handles would time another row's traffic)\n",
                cfg.upi_set, cfg.home_socket, cfg.host_socket);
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

    /* ---- topology -------------------------------------------------------- */
    /* TWO PAIR SETS (rsf_bwlat, ds 2026-09-05 s3.1).  `vpairs` is the PROBE's
     * socket (--host-node), `pairs` the PRESSURE's (--press-node, default the
     * same node).  Every run before 2026-09-05 had one node, so the pressure
     * pool was "every pair but the victim's"; that is still what it is when
     * the two nodes coincide, and the victim's pair is simply not in the
     * pressure set when they do not. */
    hbl_pair_t vpairs[HBL_MAX_PAIRS];
    int nvp = 0, nvt = 0;
    if (discover_pairs(cfg.host_node, vpairs, HBL_MAX_PAIRS, &nvp, &nvt) != 0
        || nvp < 1) {
        fprintf(stderr, "REFUSED: topology check failed on the probe node %d\n",
                cfg.host_node);
        goto out;
    }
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
        if (discover_pairs(cfg.press_node, pairs, HBL_MAX_PAIRS,
                           &npairs, &nthreads) != 0) {
            fprintf(stderr, "REFUSED: topology check failed on the pressure "
                    "node %d\n", cfg.press_node);
            goto out;
        }
    }
    const int same_sock = (cfg.press_node == cfg.host_node);
    if (npairs < (same_sock ? 2 : 1)) {
        fprintf(stderr, "REFUSED: need >= %d physical cores on node %d "
                "(found %d)\n", same_sock ? 2 : 1, cfg.press_node, npairs);
        goto out;
    }

    /* ---- victim core, in the PROBE's pair set ---------------------------- */
    int victim_pair = -1;
    if (cfg.victim_cpu >= 0) {
        for (int p = 0; p < nvp; p++) {
            if (vpairs[p].cpu[0] == cfg.victim_cpu ||
                vpairs[p].cpu[1] == cfg.victim_cpu) { victim_pair = p; break; }
        }
        if (victim_pair < 0) {
            fprintf(stderr, "REFUSED: --victim-cpu %d is not on node %d\n",
                    cfg.victim_cpu, cfg.host_node);
            goto out;
        }
        cfg.victim_cpu = (vpairs[victim_pair].cpu[0] == cfg.victim_cpu)
                         ? cfg.victim_cpu : vpairs[victim_pair].cpu[0];
    } else {
        victim_pair = 0;
        cfg.victim_cpu = vpairs[0].cpu[0];
    }
    /* The pressure pool excludes the victim's pair ONLY when they share a
     * socket; press_skip is that pair's index in `pairs`, or -1. */
    int press_skip = -1;
    for (int p = 0; p < npairs; p++)
        if (pairs[p].cpu[0] == cfg.victim_cpu || pairs[p].cpu[1] == cfg.victim_cpu)
            press_skip = p;
    /* The parent thread: pin it to an idle SMT sibling of a pressure pair so
     * it can never be scheduled onto the victim core. */
    int parent_cpu = pairs[(press_skip + 1) % npairs].cpu[1];

    int nworkers = npairs - (press_skip >= 0 ? 1 : 0);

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
     * middle of a 15-minute sweep does not leave 0x2f behind. */
    long long msr_1a4_before = plat_cpu_prefetch_read(vpairs[0].cpu[0]);
    int pf_cores = 0, pf_want = npairs;
    if (prefetch_off) {
        for (int p = 0; p < npairs; p++)
            if (plat_cpu_prefetch_off(pairs[p].cpu[0]) >= 0) pf_cores++;
        /* The probe's socket too, when it is not the pressure's: the probe
         * core and its park pool (rsf_bwlat).  Idempotent per physical core. */
        if (!same_sock) {
            pf_want += nvp;
            for (int p = 0; p < nvp; p++)
                if (plat_cpu_prefetch_off(vpairs[p].cpu[0]) >= 0) pf_cores++;
        }
    }
    printf("[prefetch] MSR 0x1a4 = %#llx as found; policy = %s",
           msr_1a4_before, prefetch_off ? "DISABLED" : "leave as found");
    if (prefetch_off) printf(" on %d/%d cores", pf_cores, pf_want);
    printf("\n");
    if (prefetch_off && pf_cores < pf_want)
        fprintf(stderr, "[warn] %d core(s) stayed prefetched — the achieved "
                "bandwidth is a mix of two regimes\n", pf_want - pf_cores);

    /* THE CPUFREQ PIN.  plat_cpu.h keeps this out of plat_cpu_pin_and_ramp()
     * on purpose -- it mutates SYSTEM-WIDE state and carries a restore
     * obligation -- so the caller wires it explicitly, here, together with the
     * atexit and signal restores that plat_cpu_freq_pin's contract demands.
     *
     * Both threads of a pair are pinned: cpufreq is per logical cpu, and the
     * interferer pool for a private-cache run sits on the victim's SMT
     * sibling. */
    if (cfg.pin_freq) {
        for (int p = 0; p < npairs; p++) {
            plat_cpu_freq_pin(pairs[p].cpu[0]);
            plat_cpu_freq_pin(pairs[p].cpu[1]);
        }
        if (!same_sock)
            for (int p = 0; p < nvp; p++) {
                plat_cpu_freq_pin(vpairs[p].cpu[0]);
                plat_cpu_freq_pin(vpairs[p].cpu[1]);
            }
        for (int i = 0; i < cfg.nicpu; i++) plat_cpu_freq_pin(cfg.icpu[i]);
        atexit(plat_cpu_freq_restore_all);
        signal(SIGINT, hbl_freq_restore_sig);
        signal(SIGTERM, hbl_freq_restore_sig);
    }
    printf("[freq] cpufreq pin = %s\n", cfg.pin_freq ? "ON" : "off");

    if (cfg.pin_uncore) pin_uncore(1);
    (void)plat_cpu_pin(parent_cpu);

    /* ---- buffers + PA proof ---------------------------------------------- */
    /* Reserve hugepages BEFORE allocating: bw_alloc needs free 2 MiB pages
     * on the node, and it has no fallback of its own that keeps PA contiguity. */
    reserve_hugepages(cfg.mem_node,
                      cfg.ws_per_core_b * (uint64_t)nworkers + cfg.ring_b);
    bw_buf_t *pbuf = bw_alloc((size_t)cfg.ws_per_core_b * nworkers,
                              cfg.mem_node, HBL_HP);
    if (!pbuf) {
        fprintf(stderr, "REFUSED: pressure buffer allocation failed\n");
        goto out;
    }
    bw_buf_describe(pbuf, "pressure");
    bw_buf_t *vring = bw_alloc((size_t)cfg.ring_b, cfg.mem_node, HBL_HP);
    if (!vring) {
        fprintf(stderr, "REFUSED: victim ring allocation failed\n");
        goto out;
    }
    bw_buf_describe(vring, "victim-ring");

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
     * the union of all samples stays ~63 MiB — LLC-resident, never DRAM.
     * With a random a the union covers ~86% of the ring, so the chase is a
     * real DRAM queue probe (cas/hop witness ~0.5-0.8). */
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

    /* ---- THE PROBE'S CHA-X WINDOW AND FAMILY (threads mode) -------------
     * (ds 2026-09-03 host-selfload-threads s3.1, s5.2 G-cha 1.)
     *
     * Everything here happens BEFORE the CHA sampler starts, because the
     * hammer needs the CHA PMON and only one owner may program those boxes at
     * a time.  It also happens after the prefetchers are off: an adjacent-line
     * prefetch inserts into the NEIGHBOUR's slice and inflates the runner-up,
     * which turns a clean localization into a rejection (or worse, a wrong
     * winner). */
    bw_buf_t *window = NULL;
    plat_addr_map_t amap;
    plat_walk_t fam;
    int probe_cha = -1, probe_cha_home = -1;
    int purity_n = 0, purity_ok = 0, window_base_cha = -1;
    int purity_wrong = 0, purity_unres = 0;
    /* rsf_bwlat: the pool's CHA and its purity census (manifest only). */
    int cha_y = -1, pool_target_cha = -1;
    int pool_pur_n = 0, pool_pur_ok = 0, pool_pur_wrong = 0, pool_pur_unres = 0;
    uint64_t win_pa = 0;
    char *win_va = NULL;
    plat_addr_map_init(&amap);
    memset(&fam, 0, sizeof fam);
    if (cfg.ladder_mode == HBL_LADDER_THREADS) {
        /* (a) ONE 1 GiB PAGE, and no fallback.  plat_addr_map_t is measured
         * inside one such page and pins PA[63:30]; a family solved for a
         * 2 MiB buffer would be a set of addresses in a window whose
         * permutation was never measured -- self-consistent, reproducible,
         * and pointing at the wrong slice (plat_addr_map.h). */
        window = bw_alloc((size_t)HBL_WINDOW_BYTES, cfg.mem_node, BW_HP_1G);
        /* hp_bytes is the page size bw_alloc ACTUALLY used, and it is the
         * only thing that can say "no 2 MiB fallback".  512 physically
         * adjacent 2 MiB pages merge into one chunk and can even land 1 GiB
         * aligned, so contiguity and alignment together still do not prove
         * the request was honoured. */
        if (!window || window->nchunks != 1 ||
            window->hp_bytes != BW_HP_1G ||
            window->chunks[0].bytes < HBL_WINDOW_BYTES) {
            fprintf(stderr, "REFUSED: the probe window needs ONE 1 GiB "
                    "hugepage on node %d (got %s). Check "
                    "/sys/devices/system/node/node%d/hugepages/"
                    "hugepages-1048576kB/free_hugepages; do NOT change "
                    "nr_hugepages, the device walker takes one from the same "
                    "pool.\n", cfg.mem_node,
                    window ? "a fragmented buffer" : "nothing", cfg.mem_node);
            goto out;
        }
        bw_buf_describe(window, "probe-window");
        win_pa = window->chunks[0].phys;
        win_va = (char *)window->chunks[0].virt;
        if (win_pa & (HBL_WINDOW_BYTES - 1)) {
            fprintf(stderr, "REFUSED: probe window PA 0x%llx is not 1 GiB "
                    "aligned\n", (unsigned long long)win_pa);
            goto out;
        }
        /* THE SAME PA-DISJOINTNESS PROOF the pressure and the ring already
         * get.  A window that overlapped a pressure stripe would put the
         * probe's family on lines 31 other threads are streaming through, and
         * the curve would be a coherence experiment wearing a queueing
         * experiment's axis.  bw_alloc cannot return an overlap today, which
         * is exactly why the check is cheap and why its absence would be
         * discovered by a wrong number rather than by a crash. */
        {
            int ok = 1;
            const bw_buf_t *others[2] = { pbuf, vring };
            for (int b2 = 0; b2 < 2 && ok; b2++)
                for (int h = 0; h < others[b2]->nchunks && ok; h++) {
                    uint64_t lo = others[b2]->chunks[h].phys;
                    uint64_t hi = lo + others[b2]->chunks[h].bytes;
                    if (lo < win_pa + HBL_WINDOW_BYTES && win_pa < hi) {
                        fprintf(stderr, "REFUSED: the probe window overlaps "
                                "%s chunk %d in PA\n",
                                b2 ? "the ring" : "a pressure stripe", h);
                        ok = 0;
                    }
                }
            if (!ok) goto out;
        }
        printf("[pa] probe window is disjoint from the pressure and the ring\n");

        /* Sparse touch + drain, so the hammer below is not measuring a page
         * fault.  Same shape as db_pool.c's window verification. */
        for (uint64_t off = 0; off < HBL_WINDOW_BYTES; off += (1ULL << 16))
            *(volatile uint64_t *)(win_va + off) = off;
        _mm_mfence();

        /* (b) the archived low table, moved onto THIS window. */
        if (plat_addr_map_load(&amap, cfg.map_in) != 0) {
            fprintf(stderr, "REFUSED: cannot read --map-in %s\n", cfg.map_in);
            goto out;
        }
        if (!amap.linear || amap.nslice < 2) {
            fprintf(stderr, "REFUSED: %s has linear=%d nslice=%d -- the XOR "
                    "model was not validated on it\n",
                    cfg.map_in, amap.linear, amap.nslice);
            goto out;
        }
        amap.base_pa  = win_pa;
        amap.base_cha = -1;

        /* WHICH SOCKET DEFINES THE FAMILY (rsf_bwlat, ds 2026-09-05 s3.3).
         * The probe's lines must share ONE HOME CHA, and under --mem-kind hdm
         * or a --pool-cha pool the home is not the requester's socket -- so
         * the base_cha hammer, the solve and the purity walk all run on the
         * HOME socket first, and the requester-side CHA X' is hammered after.
         * Every earlier shape (P2, P4) keeps its requester-first order, byte
         * for byte, because the two are only different when the sockets
         * differ and P4 already hammered X_home second. */
        const int home_first = (cfg.mem_hdm || cfg.pool_cha == HBL_POOL_SAME
                                || cfg.pool_cha == HBL_POOL_DIFF);
        hbl_pair_t hp[HBL_MAX_PAIRS];
        int hnp = 0, hnt = 0;
        int home_hammer_cpu = -1;
        const int req_hammer_cpu = vpairs[victim_pair].cpu[1];   /* idle sibling */
        if (home_first || cfg.home_socket != cfg.host_socket) {
            /* node == package for the two CPU nodes on this box, so the home
             * socket's cores are node <home_socket>'s. */
            if (discover_pairs(cfg.home_socket, hp, HBL_MAX_PAIRS, &hnp, &hnt) != 0
                || hnp < 1) {
                fprintf(stderr, "REFUSED: no cores on the home socket %d to "
                        "hammer from\n", cfg.home_socket);
                goto out;
            }
            /* The idle SMT sibling of the home socket's first core: never a
             * worker, never the probe.  Its physical core's prefetchers off,
             * for the hammer's sake. */
            home_hammer_cpu = hp[0].cpu[1];
            (void)plat_cpu_prefetch_off(hp[0].cpu[0]);
        }
        const int fam_sock = home_first ? cfg.home_socket : cfg.host_socket;
        const int fam_cpu  = home_first ? home_hammer_cpu : -1;
        int fam_cha = -1;

        /* (c) the base_cha hammer.  The table has no high table on this rig,
         * so every window costs one hammer; hammering the window's FIRST line
         * makes plat_addr_low_xor() zero by construction, so the measured CHA
         * IS base_cha with no correction to get wrong. */
        static const plat_cha_evt_t HBL_HAMMER_EVT[1] = {
            { "TOR_INSERTS.IA", CHA_EV_TOR_INSERTS, TOR_UMASK_IA,
              ((uint64_t)TOR_XTRA_IA) << TOR_XTRA_SHIFT },
        };
        plat_cha_t *ch = plat_cha_open(2);
        if (!ch) {
            fprintf(stderr, "REFUSED: plat_cha_open for the CHA hammer\n");
            goto out;
        }
        if (plat_cha_program(ch, HBL_HAMMER_EVT, 1) < 1) {
            fprintf(stderr, "REFUSED: plat_cha_program for the CHA hammer\n");
            plat_cha_close(ch);
            goto out;
        }
        uint64_t hb = 0, hs = 0;
        for (int a = 0; a < HBL_HAMMER_TRIES && window_base_cha < 0; a++)
            window_base_cha = cha_sieve_hammer(ch, fam_sock, 0, fam_cpu,
                                               (volatile void *)win_va,
                                               HBL_HAMMER_K, &hb, &hs);
        if (window_base_cha < 0) {
            fprintf(stderr, "REFUSED: the window's first line did not "
                    "localize to one CHA (best=%llu second=%llu)\n",
                    (unsigned long long)hb, (unsigned long long)hs);
            plat_cha_close(ch);
            goto out;
        }
        amap.base_cha = window_base_cha;
        fam_cha = cfg.probe_cha_req >= 0 ? cfg.probe_cha_req : window_base_cha;
        printf("[cha] window PA 0x%llx base_cha %d on socket %d (best %llu / "
               "second %llu); family CHA = %d (%s)\n",
               (unsigned long long)win_pa, window_base_cha, fam_sock,
               (unsigned long long)hb, (unsigned long long)hs, fam_cha,
               home_first ? "home socket" : "requester socket");

        /* (d) the family: the WHOLE kernel, no set constraint. */
        int rc_w = plat_walk_solve_band_full(&amap, fam_cha, 0, 0, &fam);
        if (rc_w != 0) {
            fprintf(stderr, "REFUSED: plat_walk_solve_band_full(cha %d) = %d "
                    "(-2 = that slice is unreachable from this window's "
                    "pivots)\n", fam_cha, rc_w);
            plat_cha_close(ch);
            goto out;
        }
        uint32_t bad = 0;
        if (!plat_walk_verify(&amap, &fam, &bad)) {
            fprintf(stderr, "REFUSED: the family fails its own model at "
                    "member %u -- the elimination is wrong, not the "
                    "hardware\n", bad);
            plat_cha_close(ch);
            goto out;
        }
        /* THE CLAMP (ntw_nail ds 2026-09-05 s4, arms D/E), AFTER the verify
         * so the whole kernel is checked: keeping the first m masks keeps
         * the walk on CHA X and only shortens it (plat_walk.h: "a clamped
         * family is still entirely on CHA X ... only the COUNT is short").
         * 2^13 lines = 512 KiB sits inside a peer core's 2 MiB L2, which is
         * what lets a held copy survive between the probe's visits. */
        if (cfg.family_m > 0) {
            if (cfg.family_m > fam.m) {
                fprintf(stderr, "REFUSED: --family-m %d exceeds the family's "
                        "own m = %d\n", cfg.family_m, fam.m);
                plat_cha_close(ch);
                goto out;
            }
            printf("[family] clamped m %d -> %d (%u lines, %u KiB) by --family-m\n",
                   fam.m, cfg.family_m, 1u << cfg.family_m,
                   (1u << cfg.family_m) * 64u / 1024u);
            fam.m = cfg.family_m;
        }
        /* THE SIZE GATE.  CHA X's lines can only be cached in slice X, so the
         * probe is DRAM-bound when the family is much larger than ONE slice
         * plus the probe core's L2 -- not when it is larger than the whole
         * LLC.  A clamped 2^16 family (4 MiB) is about one of those and would
         * make a cache-hit curve wearing a DRAM curve's name. */
        /* AN EXPLICIT --family-m WAIVES THE GATE (ntw_nail ds 2026-09-05 s4,
         * arms D/E): the operator asked for a cache-resident family so a
         * PEER core's copy stays in its L2 -- the streaming-store kernel
         * allocates nothing and does not care, and a read kernel on such a
         * family is an L2 hit, which the manifest's family_m_clamp says. */
        if (fam.m < 17 && cfg.family_m > 0)
            printf("[family] size gate WAIVED by --family-m: 2^%d lines is "
                   "cache-resident; a rd probe on it is not DRAM-bound\n", fam.m);
        if (fam.m < 17 && cfg.family_m == 0) {
            fprintf(stderr, "REFUSED: family m=%d (m_full=%d) is 2^%d lines = "
                    "%llu MiB -- too small to leave slice %d + an L2\n",
                    fam.m, fam.m_full, fam.m,
                    (unsigned long long)((1ULL << fam.m) * HBL_LINE >> 20),
                    fam_cha);
            plat_cha_close(ch);
            goto out;
        }
        plat_walk_print(&fam, stdout);
        printf("[family] cha %d: m=%d m_full=%d npivot=%d -> %llu lines "
               "(%llu MiB)\n", fam_cha, fam.m, fam.m_full, fam.npivot,
               (unsigned long long)(1ULL << fam.m),
               (unsigned long long)((1ULL << fam.m) * HBL_LINE >> 20));

        /* (e) G-cha 1: PURITY, measured line by line.  The solver is the one
         * part of this that can be wrong silently -- a bad elimination yields
         * addresses that are self-consistent and hit the wrong slice -- so
         * the model's verdict above is not evidence, and this is.
         *
         * WHICH LINES.  Not an even stride over the Gray index: i = k * 2^m/64
         * has its low 13 bits zero, so the Gray codes it produces only ever
         * flip the TOP six basis vectors and a sign error in any of the other
         * thirteen would pass unseen.  The set is built to exercise every
         * basis vector instead:
         *   - the base itself;
         *   - base ^ basis[j] for EVERY j -- Gray index 2^(j+1) - 1 is the
         *     member with exactly bit j set, so this is one line per kernel
         *     dimension and it is the part that catches a bad mask;
         *   - the rest spread by an odd stride, which mixes the bits rather
         *     than aligning to them. */
        uint64_t pur_pa[HBL_PURITY_N];
        int pur_n = 0;
        {
            uint64_t nfam = 1ULL << fam.m;
            uint32_t mask = (uint32_t)(nfam - 1);
            pur_pa[pur_n++] = fam.base;
            for (int j = 0; j < fam.m && pur_n < HBL_PURITY_N; j++)
                pur_pa[pur_n++] = fam.base ^ fam.basis[j];
            for (uint32_t k = 1; pur_n < HBL_PURITY_N; k++)
                pur_pa[pur_n++] = plat_walk_addr(&fam,
                                                 (k * 2654435761u) & mask, 1);
        }
        {
            volatile uint64_t *lines[HBL_PURITY_N];
            uint64_t ids[HBL_PURITY_N];
            for (int k = 0; k < pur_n; k++) {
                lines[k] = (volatile uint64_t *)(win_va +
                                                 (pur_pa[k] - win_pa));
                /* cha_sieve_verify rebuilds the PA as page_pa + id * 64, so
                 * the id must be the PAGE-RELATIVE LINE INDEX.  Passing the
                 * Gray index instead would leave every `pa` and `cha_pred`
                 * column in the CSV describing a different line than the one
                 * that was hammered. */
                ids[k] = (pur_pa[k] - win_pa) / HBL_LINE;
            }
            FILE *pf = plat_report_raw(ctx->rep, "family_purity.csv");
            if (pf) fprintf(pf, "id,pa,cha_pred,cha_meas,best,second\n");
            purity_n  = pur_n;
            purity_ok = cha_sieve_verify_ex(ch, fam_sock, 0, fam_cpu,
                                            lines, ids, pur_n,
                                            HBL_HAMMER_K, fam_cha,
                                            win_pa, &amap, pf,
                                            HBL_HAMMER_TRIES,
                                            &purity_wrong, &purity_unres);
            if (pf) fflush(pf);
            if (fam_cpu >= 0) (void)plat_cpu_pin(parent_cpu);
            printf("[family] purity %d/%d on CHA %d socket %d "
                   "(%d wrong, %d unresolved; %d single-basis members)\n",
                   purity_ok, purity_n, fam_cha, fam_sock,
                   purity_wrong, purity_unres, fam.m);
            /* THE TWO FAILURE MODES ARE NOT THE SAME FAILURE (cha_sieve.h).
             * A line that localized to ANOTHER slice means the elimination is
             * wrong and every number this run would produce is about the
             * wrong slice -- zero tolerance.  A line the hammer could not
             * localize after HBL_HAMMER_TRIES attempts is the INSTRUMENT
             * saying it does not know, in a window where ambient uncore
             * traffic drowned a 2000-iteration loop; it says nothing about
             * the family.  Measured 2026-09-03: 1 line in 64, best 5707
             * against second 4371, on a member that hammered cleanly in the
             * previous run.  A few of those are tolerated AND RECORDED
             * (purity_unresolved in the manifest); rejecting on them would
             * make a 37-run campaign a coin flip. */
            if (purity_wrong > 0) {
                fprintf(stderr, "REFUSED (G-cha 1): %d of %d sampled family "
                        "lines localized to a DIFFERENT CHA than %d. The "
                        "elimination is wrong or the map is stale for this "
                        "boot -- re-run imc_pa_mapping before this probe.\n",
                        purity_wrong, purity_n, fam_cha);
                plat_cha_close(ch);
                goto out;
            }
            if (purity_unres > HBL_PURITY_UNRES_MAX) {
                fprintf(stderr, "REFUSED (G-cha 1): %d of %d sampled lines did "
                        "not localize to any CHA after %d tries (limit %d). "
                        "None went to the WRONG slice, so this is the hammer "
                        "losing to ambient traffic, not a bad family -- but at "
                        "this rate the check is not checking anything. Make "
                        "sure the box is idle.\n",
                        purity_unres, purity_n, HBL_HAMMER_TRIES,
                        HBL_PURITY_UNRES_MAX);
                plat_cha_close(ch);
                goto out;
            }
        }

        /* (f) THE OTHER SOCKET'S CHA FOR THE SAME FAMILY.  The home CHA of a
         * PA is a property of the PA, and so is the requester-side CHA; each
         * is hammered from a core of ITS socket, where the request is an
         * ordinary IA one (from the other socket it would be RRQ, which
         * TOR_INSERTS.IA cannot see -- doc/opened_issues/home_cha_rrq_class).
         *
         * Requester-first (P2 / P4): the family was solved on the requester's
         * table, so X = fam_cha and X_home is what is hammered here.
         * Home-first (rsf_bwlat): the family was solved on the HOME table, so
         * X_home = fam_cha and the requester's X' is hammered here.
         *
         * ON A FAMILY MEMBER, not on the window's first line: with an explicit
         * --probe-cha the family's base is somewhere else in the window, and
         * the first line's CHA is then the CHA of a line the probe never
         * touches. */
        if (cfg.home_socket == cfg.host_socket) {
            probe_cha = probe_cha_home = fam_cha;   /* P2: one socket, one CHA */
        } else {
            const int osock = home_first ? cfg.host_socket : cfg.home_socket;
            const int ocpu  = home_first ? req_hammer_cpu : hp[0].cpu[0];
            if (!home_first) (void)plat_cpu_prefetch_off(hp[0].cpu[0]);
            volatile void *fbase = (volatile void *)(win_va +
                                                     (fam.base - win_pa));
            uint64_t b2 = 0, s2 = 0;
            int ocha = -1;
            for (int a = 0; a < HBL_HAMMER_TRIES && ocha < 0; a++)
                ocha = cha_sieve_hammer(ch, osock, 0, ocpu, fbase,
                                        HBL_HAMMER_K, &b2, &s2);
            if (ocha < 0) {
                (void)plat_cpu_pin(parent_cpu);
                fprintf(stderr, "REFUSED: the family did not localize on "
                        "socket %d (best=%llu second=%llu)\n", osock,
                        (unsigned long long)b2, (unsigned long long)s2);
                plat_cha_close(ch);
                goto out;
            }
            printf("[cha] family CHA on socket %d = %d (best %llu / second "
                   "%llu)\n", osock, ocha, (unsigned long long)b2,
                   (unsigned long long)s2);

            /* THE OTHER HALF OF G-cha 1 (ds section 5.2): the family must be
             * pure on BOTH sockets, or the difference taken on the second
             * socket is over a slice the probe only sometimes uses.  Same
             * sample set, hammered from that socket's core. */
            volatile uint64_t *hlines[HBL_PURITY_N];
            uint64_t hids[HBL_PURITY_N];
            for (int k = 0; k < pur_n; k++) {
                hlines[k] = (volatile uint64_t *)(win_va +
                                                  (pur_pa[k] - win_pa));
                hids[k] = (pur_pa[k] - win_pa) / HBL_LINE;
            }
            FILE *hf = plat_report_raw(ctx->rep, home_first
                                       ? "family_purity_requester.csv"
                                       : "family_purity_home.csv");
            if (hf) fprintf(hf, "id,pa,cha_pred,cha_meas,best,second\n");
            int hwrong = 0, hunres = 0;
            int hok = cha_sieve_verify_ex(ch, osock, 0, ocpu,
                                          hlines, hids, pur_n, HBL_HAMMER_K,
                                          ocha, win_pa, NULL, hf,
                                          HBL_HAMMER_TRIES, &hwrong, &hunres);
            if (hf) fflush(hf);
            (void)plat_cpu_pin(parent_cpu);      /* back where we belong */
            printf("[family] purity %d/%d on CHA %d socket %d "
                   "(%d wrong, %d unresolved)\n", hok, pur_n, ocha,
                   osock, hwrong, hunres);
            if (hwrong > 0 || hunres > HBL_PURITY_UNRES_MAX) {
                fprintf(stderr, "REFUSED (G-cha 1, socket %d): %d wrong / %d "
                        "unresolved of %d sampled family lines on CHA %d. The "
                        "difference on that socket would be taken over a "
                        "slice the probe only sometimes uses.\n",
                        osock, hwrong, hunres, pur_n, ocha);
                plat_cha_close(ch);
                goto out;
            }
            purity_n    += pur_n;
            purity_ok   += hok;
            purity_wrong += hwrong;
            purity_unres += hunres;
            if (home_first) { probe_cha_home = fam_cha; probe_cha = ocha; }
            else            { probe_cha = fam_cha; probe_cha_home = ocha; }
        }

        /* (g) THE PRESSURE POOL (rsf_bwlat, ds 2026-09-05 s3.3): k more 1 GiB
         * windows, each hammered once on the HOME socket for its base_cha,
         * then the family of the pool's CHA solved on the same low table.
         * `same` = X_home's family, `diff` = Y's.  Purity per window on the
         * home socket (the construction), the requester CHA per window only
         * RECORDED (ds s3.3 last item: it need not equal X'). */
        if (cfg.pool_cha == HBL_POOL_SAME || cfg.pool_cha == HBL_POOL_DIFF) {
            if (cfg.pool_cha == HBL_POOL_DIFF) {
                cha_y = cfg.diff_cha_req >= 0 ? cfg.diff_cha_req
                                              : (probe_cha_home ^ 16);
                if (cha_y == probe_cha_home) {
                    fprintf(stderr, "REFUSED: --diff-cha %d is the probe's own "
                            "home CHA\n", cha_y);
                    plat_cha_close(ch);
                    goto out;
                }
            }
            const int target = (cfg.pool_cha == HBL_POOL_SAME) ? probe_cha_home
                                                                : cha_y;
            FILE *ppf = plat_report_raw(ctx->rep, "pool_purity.csv");
            if (ppf) fprintf(ppf, "window,id,pa,cha_pred,cha_meas,best,second\n");
            g_pool_m = 64;
            for (int w = 0; w < cfg.pool_windows; w++) {
                bw_buf_t *pw = bw_alloc((size_t)HBL_WINDOW_BYTES, cfg.mem_node,
                                        BW_HP_1G);
                if (!pw || pw->nchunks != 1 || pw->hp_bytes != BW_HP_1G ||
                    pw->chunks[0].bytes < HBL_WINDOW_BYTES ||
                    (pw->chunks[0].phys & (HBL_WINDOW_BYTES - 1))) {
                    fprintf(stderr, "REFUSED: pool window %d needs ONE 1 GiB "
                            "hugepage on node %d (got %s); the runner reserves "
                            "--pool-windows + 1 of them\n", w, cfg.mem_node,
                            pw ? "a fragmented buffer" : "nothing");
                    if (pw) bw_free(pw);
                    plat_cha_close(ch);
                    goto out;
                }
                g_pool_buf[w] = pw;
                hbl_fwin_t *fwn = &g_pool[w];
                memset(fwn, 0, sizeof *fwn);
                fwn->pa = pw->chunks[0].phys;
                fwn->va = (char *)pw->chunks[0].virt;
                fwn->rs_cha = -1;
                /* Distinct pages, so disjoint by construction; checked anyway
                 * against the probe window and every earlier pool window. */
                if (fwn->pa == win_pa) {
                    fprintf(stderr, "REFUSED: pool window %d is the probe's "
                            "window\n", w);
                    plat_cha_close(ch); goto out;
                }
                for (int v = 0; v < w; v++)
                    if (g_pool[v].pa == fwn->pa) {
                        fprintf(stderr, "REFUSED: pool windows %d and %d share "
                                "a page\n", v, w);
                        plat_cha_close(ch); goto out;
                    }
                for (uint64_t off = 0; off < HBL_WINDOW_BYTES; off += (1ULL << 16))
                    *(volatile uint64_t *)(fwn->va + off) = off;
                _mm_mfence();
                uint64_t wb = 0, ws2 = 0;
                for (int a = 0; a < HBL_HAMMER_TRIES && fwn->base_cha <= 0 && a < 8; a++) {
                    fwn->base_cha = cha_sieve_hammer(ch, cfg.home_socket, 0,
                                                     home_hammer_cpu,
                                                     (volatile void *)fwn->va,
                                                     HBL_HAMMER_K, &wb, &ws2);
                    if (fwn->base_cha >= 0) break;
                }
                if (fwn->base_cha < 0) {
                    (void)plat_cpu_pin(parent_cpu);
                    fprintf(stderr, "REFUSED: pool window %d's first line did "
                            "not localize on socket %d (best=%llu second=%llu)\n",
                            w, cfg.home_socket, (unsigned long long)wb,
                            (unsigned long long)ws2);
                    plat_cha_close(ch); goto out;
                }
                plat_addr_map_t amw = amap;
                amw.base_pa  = fwn->pa;
                amw.base_cha = fwn->base_cha;
                int rc_p = plat_walk_solve_band_full(&amw, target, 0, 0, &fwn->fam);
                if (rc_p != 0) {
                    (void)plat_cpu_pin(parent_cpu);
                    fprintf(stderr, "REFUSED: pool window %d: solve(cha %d) = %d\n",
                            w, target, rc_p);
                    plat_cha_close(ch); goto out;
                }
                uint32_t badm = 0;
                if (!plat_walk_verify(&amw, &fwn->fam, &badm) || fwn->fam.m < 17) {
                    (void)plat_cpu_pin(parent_cpu);
                    fprintf(stderr, "REFUSED: pool window %d: family fails its "
                            "model at %u or is too small (m=%d)\n", w, badm,
                            fwn->fam.m);
                    plat_cha_close(ch); goto out;
                }
                if ((uint32_t)fwn->fam.m < g_pool_m) g_pool_m = (uint32_t)fwn->fam.m;
                /* G-pool-cha (ds s5.2): base and one member per basis vector
                 * of the first seven, hammered on the home socket. */
                uint64_t ppa[8];
                int pn = 0;
                ppa[pn++] = fwn->fam.base;
                for (int jj = 0; jj < fwn->fam.m && pn < 8; jj++)
                    ppa[pn++] = fwn->fam.base ^ fwn->fam.basis[jj];
                volatile uint64_t *pl[8];
                uint64_t pid[8];
                for (int k = 0; k < pn; k++) {
                    pl[k]  = (volatile uint64_t *)(fwn->va + (ppa[k] - fwn->pa));
                    pid[k] = (ppa[k] - fwn->pa) / HBL_LINE;
                }
                if (ppf) fprintf(ppf, "# window %d pa 0x%llx base_cha %d\n", w,
                                 (unsigned long long)fwn->pa, fwn->base_cha);
                int pwr = 0, pun = 0;
                int pok = cha_sieve_verify_ex(ch, cfg.home_socket, 0,
                                              home_hammer_cpu, pl, pid, pn,
                                              HBL_HAMMER_K, target, fwn->pa,
                                              &amw, ppf, HBL_HAMMER_TRIES,
                                              &pwr, &pun);
                pool_pur_n += pn; pool_pur_ok += pok;
                pool_pur_wrong += pwr; pool_pur_unres += pun;
                if (pwr > 0 || pun > 1) {
                    (void)plat_cpu_pin(parent_cpu);
                    fprintf(stderr, "REFUSED (G-pool-cha): window %d: %d wrong, "
                            "%d unresolved of %d sampled pool lines on home "
                            "CHA %d\n", w, pwr, pun, pn, target);
                    plat_cha_close(ch); goto out;
                }
                /* The requester-side CHA of this window's family: recorded,
                 * and only "one CHA within the window" is checked (-2 = the
                 * three sampled members disagreed). */
                if (cfg.host_socket != cfg.home_socket) {
                    int agree = -1, mixed = 0;
                    for (int k = 0; k < 3 && k < pn; k++) {
                        uint64_t rb = 0, rs2 = 0;
                        int rc_ = -1;
                        for (int a = 0; a < HBL_HAMMER_TRIES && rc_ < 0; a++)
                            rc_ = cha_sieve_hammer(ch, cfg.host_socket, 0,
                                                   req_hammer_cpu, pl[k],
                                                   HBL_HAMMER_K, &rb, &rs2);
                        if (rc_ < 0) continue;
                        if (agree < 0) agree = rc_;
                        else if (agree != rc_) mixed = 1;
                    }
                    fwn->rs_cha = mixed ? -2 : agree;
                }
                printf("[pool] window %d PA 0x%llx base_cha %d -> family cha %d "
                       "m=%d purity %d/%d (%d wrong %d unres) rs_cha %d\n",
                       w, (unsigned long long)fwn->pa, fwn->base_cha, target,
                       fwn->fam.m, pok, pn, pwr, pun, fwn->rs_cha);
            }
            if (ppf) fflush(ppf);
            (void)plat_cpu_pin(parent_cpu);
            g_npool = cfg.pool_windows;
            pool_target_cha = target;
            printf("[pool] %s: %d windows x 2^%u lines on home CHA %d = %llu MiB\n",
                   cfg.pool_cha_s, g_npool, g_pool_m, target,
                   (unsigned long long)(((uint64_t)g_npool << g_pool_m) * HBL_LINE >> 20));
        }
        plat_cha_close(ch);
        /* plat_cha_close() restores the uncore ratio it saved -- which is
         * nothing, because this handle never pinned it -- and unfreezes.
         * Re-assert OUR pin so the class-window ns conversion still holds. */
        if (cfg.pin_uncore) pin_uncore(1);
    }

    /* ---- the third-party interferer pool ---------------------------------
     * Started ONCE and parked; the `go` flag is flipped per cell.  Two
     * reasons, both from device_bw_lat_probe's README: hi_interf_release()
     * ZEROES the counters, so a snapshot taken before a release cannot be
     * differenced against one taken after it; and a pool released once for a
     * whole run would interfere in cell 0 and silently do nothing after. */
    hi_interf_pool_t ipool;
    bw_buf_t *ibuf = NULL;
    int have_pool = 0;
    /* The victim has no cursor to be inside of -- it loops.  Pinning this at
     * 0 and opening the window to the whole extent turns hi_window's sliding
     * inwin draw into a uniform draw over the victim's entire ring. */
    static _Atomic uint64_t ring_cur_block = 0;
    if (cfg.interf_group != HI_G_NONE) {
        hi_interf_cfg_t ipc;
        uint64_t ring_blocks = cfg.ring_b / HI_BLOCK_BYTES;
        /* The unrel_* arena is a SEPARATE allocation on the memory node:
         * same home, addresses neither the victim nor the pressure touches. */
        ibuf = bw_alloc((size_t)cfg.interf_bytes, cfg.mem_node, BW_HP_2M);
        if (!ibuf) {
            fprintf(stderr, "REFUSED: interferer arena bw_alloc(%llu, node %d) "
                    "failed\n", (unsigned long long)cfg.interf_bytes,
                    cfg.mem_node);
            goto out;
        }
        bw_buf_describe(ibuf, "interf-unrel");
        hi_flush_init();
        memset(&ipc, 0, sizeof(ipc));
        ipc.group         = cfg.interf_group;
        ipc.nthreads      = cfg.interf_threads;
        ipc.cpus          = cfg.icpu;
        ipc.unrel_base    = (char *)ibuf->chunks[0].virt;
        ipc.unrel_lines   = cfg.interf_bytes / 64u;
        ipc.extent_base   = (char *)vring->base;
        ipc.extent_blocks = ring_blocks;
        ipc.wb_blocks     = 1;
        ipc.wa_blocks     = 1;
        ipc.w_in_blocks   = ring_blocks;   /* the WHOLE ring, see above */
        ipc.cur_block     = &ring_cur_block;
        /* ONE draw mechanism for every ring size (2026-08-20).  The block
         * picker above cannot express a ring smaller than HI_BLOCK_BYTES, and
         * the path1 figure set needs an L1 rung (32 KiB) and an L2 rung
         * (1 MiB) beside the 8 MiB LLC one.  extent_lines makes the pool draw
         * uniformly over the whole ring directly.  For the 8 MiB ring that is
         * the SAME distribution the block path produced -- cur pinned at 0,
         * window = 4 blocks, so blk = rnd%4 and line = rnd%32768 is already
         * uniform over 131072 lines -- but not the same RNG stream, so runs
         * before this date reproduce their distribution and not their exact
         * address sequence.  Nothing in the measurement depended on the
         * sequence. */
        if (interf_is_ring) ipc.extent_lines = cfg.ring_b / 64u;
        ipc.pin_freq      = 1;
        /* The victim ring is 8 pointers per 64 B line, so +HI_STORE_OFF is a
         * LIVE pointer, not the dead space hi_chain's layout leaves there.
         * A plain byte store corrupts it and the victim segfaults following
         * it (observed 2026-08-20 before this line existed). */
        ipc.preserve_store = 1;
        ipc.chunk_lines    = (uint64_t)cfg.interf_chunk_lines;
        if (hi_interf_start(&ipool, &ipc) != 0) {
            fprintf(stderr, "REFUSED: hi_interf_start failed\n");
            goto out;
        }
        have_pool = 1;
        printf("[interf] %s on %d cpus, %.2f GiB/s, chunk %d lines/thread/wave, "
               "ring %llu lines (%llu blocks), unrel arena %llu B on node %d\n",
               cfg.interf_group_s, cfg.interf_threads, cfg.interf_target,
               cfg.interf_chunk_lines,
               (unsigned long long)ipc.extent_lines,
               (unsigned long long)ring_blocks,
               (unsigned long long)cfg.interf_bytes, cfg.mem_node);
    }

    /* ---- pressure workers ------------------------------------------------ */
    hbl_ctl_t ctl;
    memset(&ctl, 0, sizeof(ctl));
    ctl.nworkers = (uint64_t)nworkers;       /* one worker per pressure pair */
    hbl_worker_t workers[HBL_MAX_PAIRS];
    memset(workers, 0, sizeof(workers));
    int n = 0;
    for (int p = 0; p < npairs; p++) {
        if (p == press_skip) continue;
        hbl_worker_t *wk = &workers[n];
        wk->ctl          = &ctl;
        wk->stripe       = (const char *)pbuf->base + (uint64_t)n * cfg.ws_per_core_b;
        wk->stripe_bytes = cfg.ws_per_core_b;
        wk->chunk_bytes  = cfg.chunk;
        wk->cpu          = pairs[p].cpu[0];
        wk->kind         = cfg.press_kind;
        wk->flush_kind   = cfg.flush_kind;
        wk->pool_mode    = cfg.stripe_pool;
        wk->ready = 0; wk->parked = 1; wk->lines = 0;
        /* In target mode every worker is always released and `active` is a
         * no-op, so that path is byte-for-byte what it was.  In threads mode
         * hbl_release_n() sets it per cell. */
        wk->active = (cfg.ladder_mode != HBL_LADDER_THREADS);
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
           cfg.victim_cpu, vpairs[victim_pair].cpu[1]);

    /* ---- victim thread --------------------------------------------------- */
    memset(&g_victim, 0, sizeof(g_victim));
    g_victim.ring = (void *const *)vring->base;
    g_victim.hops = (unsigned)cfg.hops;
    /* ring_slots, NOT vring->bytes/8.  bw_alloc rounds the request up to a
     * whole hugepage, so a ring smaller than 2 MiB gets a buffer bigger than
     * the region the permutation above filled; walking the surplus chases a
     * zeroed slot and segfaults.  Unreachable while the floor was 8 MiB (any
     * power of two >= 8 MiB is a multiple of 2 MiB), reachable as soon as
     * --expect hit lowers it. */
    g_victim.slots = ring_slots;
    g_victim.op_wr = cfg.vic_wr;
    g_victim.buf   = (char *)vring->base;
    g_victim.nlines = cfg.ring_b / HBL_LINE;
    g_victim.vop   = cfg.vop;
    if (cfg.vop >= HBL_VOP_RD) {
        /* THE PROBE'S WORLD: one family, one window, one histogram.
         * hops = 1 -- a sample here is ONE line, so there is no per-hop
         * divisor and victim_dist() must not apply one. */
        g_victim.fam      = &fam;
        g_victim.win_va   = win_va;
        g_victim.win_pa   = win_pa;
        g_victim.fam_mask = (uint32_t)((1ULL << fam.m) - 1);
        g_victim.fam_i    = 0;
        g_victim.fam_pa   = fam.base;
        g_victim.hops     = 1;
        cfg.hops          = 1;
        double tpn = host_timer_tsc_per_ns();
        g_victim.ns_per_tick = tpn > 0.0 ? 1.0 / tpn : 0.0;
        g_victim.hist = calloc(HBL_HIST_N, sizeof *g_victim.hist);
        g_victim.raw  = calloc(HBL_RAW_POINTS, sizeof *g_victim.raw);
        if (!g_victim.hist || !g_victim.raw) {
            fprintf(stderr, "REFUSED: probe histogram allocation failed\n");
            goto out;
        }
        if (cfg.vop == HBL_VOP_WRRFO) {
            g_victim.hist_rfo = calloc(HBL_HIST_N, sizeof *g_victim.hist_rfo);
            g_victim.hist_wb  = calloc(HBL_HIST_N, sizeof *g_victim.hist_wb);
            if (!g_victim.hist_rfo || !g_victim.hist_wb) {
                fprintf(stderr, "REFUSED: wr_rs half-histogram allocation failed\n");
                goto out;
            }
        }
        /* raw_k is filled in after solo_before has said how fast this kernel
         * samples; until then keep everything, so a run that never reaches
         * the first cell still has an ordered vector to look at. */
        g_victim.raw_k = 1;
        printf("[probe] op=%s fence=%s family cha %d, %llu lines, "
               "window VA %p PA 0x%llx\n",
               cfg.vop == HBL_VOP_RD ? "rd" :
               cfg.vop == HBL_VOP_NT ? "nt" :
               cfg.vop == HBL_VOP_WRRFO ? "wr_rfo_wb" : "wb",
               cfg.vop == HBL_VOP_RD ? "lfence" : "mfence",
               probe_cha, (unsigned long long)(1ULL << fam.m),
               (void *)win_va, (unsigned long long)win_pa);
    }
    if (cfg.vic_wr && cfg.vop < HBL_VOP_RD) {
        /* The empty bracket: the same rdtsc pair around an MFENCE with no
         * flush, measured on THIS core before any pass.  rw_wprobe.c does the
         * same and for the same reason -- an unbracketed 2 ns read of a
         * 100 ns event is fine, an unbracketed 2 ns read of a 20 ns one is
         * not.  Median of 4096 so one descheduled sample cannot set it. */
        static uint64_t fr[4096];
        for (int i = 0; i < 4096; i++) fr[i] = 0;      /* pre-touch */
        for (int i = 0; i < 4096; i++) {
            uint64_t t0 = host_tsc_begin();
            _mm_mfence();
            fr[i] = host_tsc_end(t0);
        }
        plat_dist_t fd;
        double fq[1] = { 0.50 }, fout[1] = { 0 };
        plat_dist_q_u64(fr, 4096, fq, fout, 1);
        plat_dist_u64(fr, 4096, &fd);
        g_victim.frame = (uint64_t)fout[0];
        printf("[victim] write op: MFENCE frame = %llu ticks (%.1f ns)\n",
               (unsigned long long)g_victim.frame,
               (double)host_tsc_to_ns(g_victim.frame));
    }
    g_victim.cpu  = cfg.victim_cpu;
    g_victim.waiting = 1;
    if (pthread_create(&g_victim.thr, NULL, hbl_victim_fn, &g_victim) != 0) {
        fprintf(stderr, "REFUSED: victim thread create failed\n");
        goto out;
    }
    while (!g_victim.ready) _mm_pause();

    /* ---- the peer toucher's thread (ntw_nail) --------------------------- */
    memset(&g_peer, 0, sizeof g_peer);
    g_peer.mode = cfg.peer_mode;
    if (cfg.peer_mode != HBL_PEER_NONE) {
        if (cfg.vop < HBL_VOP_RD) {
            fprintf(stderr, "REFUSED: --peer-touch needs a family probe "
                    "(the thread ladder's rd / nt / wb kernels)\n");
            goto out;
        }
        for (int p2 = 0; p2 < nvp; p2++) {
            if (vpairs[p2].cpu[0] == cfg.peer_cpu || vpairs[p2].cpu[1] == cfg.peer_cpu) {
                fprintf(stderr, "REFUSED: --peer-touch %d is on the probe's own "
                        "node %d; the peer is the OTHER socket\n",
                        cfg.peer_cpu, cfg.host_node);
                goto out;
            }
        }
        g_peer.cpu      = cfg.peer_cpu;
        g_peer.depth    = cfg.peer_depth;
        g_peer.fam      = g_victim.fam;
        g_peer.win_va   = g_victim.win_va;
        g_peer.win_pa   = g_victim.win_pa;
        g_peer.fam_mask = g_victim.fam_mask;
        /* Half a family out of phase with the probe's cursor (both start at
         * 0): the two walk the same ring, and starting apart keeps the peer
         * from sitting on the probe's line for the first pass. */
        g_peer.fam_i    = 0;
        g_peer.fam_pa   = fam.base;
        for (uint32_t k = 0; k < (g_peer.fam_mask + 1) / 2; k++) (void)hbl_peer_step(&g_peer);
        g_peer.waiting  = 1;
        if (pthread_create(&g_peer.thr, NULL, hbl_peer_fn, &g_peer) != 0) {
            fprintf(stderr, "REFUSED: peer thread create failed\n");
            goto out;
        }
        while (!g_peer.ready) _mm_pause();
        printf("[peer] cpu %d, mode %s, depth %d, on the probe's family "
               "(2^%d lines), half a family ahead\n", cfg.peer_cpu,
               cfg.peer_mode_s, cfg.peer_depth, fam.m);
    }

    /* ---- witnesses ------------------------------------------------------- */
    bw_imc_t *imc = NULL;
    if (strcmp(cfg.imc_witness, "off") != 0) {
        /* The CAS happens at the iMC of the socket that HOMES the memory,
         * which is mem_node, not the socket the cores are on. */
        imc = bw_imc_open(cfg.home_socket);
        if (!imc) fprintf(stderr, "[warn] bw_imc_open failed — imc columns empty\n");
    }
    /* The HOME socket's M2M boxes.  plat_pmon_imc is already on this program's
     * link line through COMPAT_BW_PMON_SRCS, so this is a reader, not a new
     * dependency.  WHICH four events depends on --m2m-set, whose default
     * `dir` is the fixed directory table every run before 2026-09-04 used
     * (HBL_M2M_SETS[0], with its encodings and their provenance). */
    const hbl_m2m_set_t *m2ms = &HBL_M2M_SETS[cfg.m2m_sid];
    plat_imc_t *m2m = plat_m2m_open(cfg.home_socket, m2ms->ev, 4);
    if (!m2m)
        fprintf(stderr, "[warn] plat_m2m_open failed - m2m columns empty\n");
    else
        printf("[m2m] socket %d set %s: %d boxes, %d unavailable counters\n",
               cfg.home_socket, m2ms->name, plat_imc_nbox(m2m),
               plat_imc_unavailable(m2m));
    /* ---- the cross-socket segment (ds 2026-09-04 s5.1 rows U1-U6) -------
     * TWO handles, one per socket, both on the SAME PMU -- which is not two
     * handles on one PMU instance: uncore_m3upi_N / uncore_upi_N boxes are
     * per LINK and shared by the packages, and the socket argument picks
     * which package's CPU perf_event_open is called on.  Either end may be
     * empty (nreq / nhome == 0), and an end that fails to open leaves its
     * columns empty rather than the run invalid: the segment is one of many
     * in the chain, and a missing one is reported by the identity gate. */
    const hbl_upi_set_t *upis = cfg.upi_sid >= 0 ? &HBL_UPI_SETS[cfg.upi_sid]
                                                 : NULL;
    plat_imc_t *upi_r = NULL, *upi_h = NULL;
    if (upis) {
        plat_imc_t *(*openf)(int, const plat_imc_evt_t *, int) =
            strcmp(upis->pmu, "uncore_upi") == 0 ? plat_upi_open
                                                 : plat_m3upi_open;
        if (upis->nreq > 0) {
            upi_r = openf(cfg.host_socket, upis->req, upis->nreq);
            if (!upi_r)
                fprintf(stderr, "[warn] %s open on socket %d failed - upi_r* "
                        "columns empty\n", upis->pmu, cfg.host_socket);
            else
                printf("[upi] %s set %s requester socket %d: %d boxes, %d "
                       "unavailable\n", upis->pmu, upis->name, cfg.host_socket,
                       plat_imc_nbox(upi_r), plat_imc_unavailable(upi_r));
        }
        if (upis->nhome > 0) {
            upi_h = openf(cfg.home_socket, upis->home, upis->nhome);
            if (!upi_h)
                fprintf(stderr, "[warn] %s open on socket %d failed - upi_h* "
                        "columns empty\n", upis->pmu, cfg.home_socket);
            else
                printf("[upi] %s set %s home socket %d: %d boxes, %d "
                       "unavailable\n", upis->pmu, upis->name, cfg.home_socket,
                       plat_imc_nbox(upi_h), plat_imc_unavailable(upi_h));
        }
    }
    /* The iMC boxes carry TWO handles in this probe (bw_imc's CAS pair and
     * bw_imc_queue's RPQ quad) = six events on four counters, so the kernel
     * rotates and plat_imc_snap() scales the counts back up.  Record the worst
     * ratio: below 1.0 the CAS and RPQ columns are ESTIMATES.  The M2M box is
     * a different PMU with its own four counters and does not rotate. */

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
        /* THE TID (ds 2026-09-03 s4.2, s9 item 8).  A group that declares the
         * probe role is programmed with FILTER0 = the probe core's tid on
         * every box; every other group is programmed with the filter OFF.
         * The tid is the SOCKET-SCOPED core id, not the Linux cpu number, and
         * the enable bit and the field are written together -- separately is
         * plat_msr.h's "classic silent zero". */
        if (bw_pmon_sfb_tid_role(cfg.cha_gid) == BW_PMON_TID_PROBE) {
            int core = plat_cpu_core_id(cfg.victim_cpu);
            if (core < 0) {
                fprintf(stderr, "REFUSED: cannot read core_id of cpu %d for "
                        "the FILTER0 tid\n", cfg.victim_cpu);
                goto out;
            }
            cfg.cha_tid_probe = (int)CHA_FILTER0_TID(core, 0);
        } else {
            cfg.cha_tid_probe = PLAT_CHA_SAMPLER_TID_OFF;
        }
        tor = plat_cha_sampler_start_tid(&sc, ev,
                                         PLAT_CHA_SAMPLER_MAX_EVENTS,
                                         cfg.cha_tid_probe);
        if (!tor)
            fprintf(stderr, "[warn] cha sampler failed — tor columns empty\n");
        else
            printf("[cha] group %s (tid %d, %d/%d boxes active): "
                   "%s / %s / %s / %s\n", cfg.cha_group, cfg.cha_tid_probe,
                   plat_cha_sampler_nactive(tor, cfg.host_socket), NUM_CHA,
                   bw_pmon_slot_name(cfg.cha_gid, 0),
                   bw_pmon_slot_name(cfg.cha_gid, 1),
                   bw_pmon_slot_name(cfg.cha_gid, 2),
                   bw_pmon_slot_name(cfg.cha_gid, 3));
    }
    /* Decomposition witnesses (schema v2). RPQ lives at the iMC of the
     * socket that HOMES the memory; the vcore pair is per-cpu on the victim
     * core (its SMT sibling is idle by construction). Failure of either is a
     * warning: the columns stay empty, the run stays valid. */
    /* The iMC queue programming follows the VICTIM's direction: a writeback
     * probe waits in the WRITE pending queue, and the read flavour would
     * report a queue it never enters.  Four events either way, so nothing is
     * multiplexed inside this handle. */
    bw_imc_queue_t *rpq = cfg.vic_wr ? bw_imc_queue_open_wr(cfg.home_socket)
                                     : bw_imc_queue_open(cfg.home_socket);
    if (!rpq) fprintf(stderr, "[warn] bw_imc_queue_open failed — rpq columns empty\n");
    int vset = BW_VCORE_SET_OFFCORE;
    if (cfg.expect_hit)
        vset = strcmp(cfg.hit_vcore, "xsnp") ? BW_VCORE_SET_LEVELS
                                             : BW_VCORE_SET_XSNP;
    else if (cfg.ladder_mode == HBL_LADDER_THREADS && cfg.vop == HBL_VOP_RD)
        vset = BW_VCORE_SET_LEVELS;      /* ds s5.1: the rd probe's witness */
    /* --vcore-set OVERRIDES the inference above (ds 2026-09-04 s5.1 rows 1
     * and 1').  The census needs the offcore RESIDENCY pair on the read
     * kernel and the streaming-store set on the NT one; neither can share
     * four counters with the level mix, so the choice is exclusive and the
     * flag is how a run says which question it is asking.  G-shallow knows
     * about the substitution -- see its `!cfg->vcore_levels` branch. */
    if (cfg.vcore_set[0]) {
        vset = strcmp(cfg.vcore_set, "store") == 0 ? BW_VCORE_SET_STORE
                                                   : BW_VCORE_SET_OFFCORE;
        if (cfg.expect_hit)
            printf("[vcore] --vcore-set %s overrides --expect hit's %s\n",
                   cfg.vcore_set, cfg.hit_vcore);
    }
    cfg.vcore_levels = (vset == BW_VCORE_SET_LEVELS);
    bw_vcore_t *vcore = bw_vcore_open_set(cfg.victim_cpu, vset);
    if (!vcore) fprintf(stderr, "[warn] bw_vcore_open failed — vcore columns empty\n");

    /* ---- manifest -------------------------------------------------------- */
    plat_report_kv_int(ctx->rep, "schema_version", 6);
    /* raw_datadir/ holds TSC ticks per sample; this and victim_hops are
     * the whole conversion to ns per hop. Without it the vectors are
     * unitless and the run is not self-describing. */
    plat_report_kv_dbl(ctx->rep, "tsc_per_ns", host_timer_tsc_per_ns());
    plat_report_kv(ctx->rep, "interf_group", "%s", cfg.interf_group_s);
    plat_report_kv_int(ctx->rep, "interf_threads",
                       have_pool ? cfg.interf_threads : 0);
    plat_report_kv_int(ctx->rep, "interf_chunk_lines",
                       have_pool ? cfg.interf_chunk_lines : 0);
    plat_report_kv_dbl(ctx->rep, "interf_target_gib_s",
                       have_pool ? cfg.interf_target : 0.0);
    /* Which axis this run measures.  Under "hit" the four vcore_* CSV
     * columns carry the retired-load level mix, not the offcore pair -- the
     * columns keep their generic names, exactly as BW_VCORE_SET_WALK does. */
    plat_report_kv(ctx->rep, "expect", "%s", cfg.expect);
    plat_report_kv(ctx->rep, "vcore_set", "%s", vcore_set_name(&cfg));
    plat_report_kv(ctx->rep, "experiment", "host_bw_lat_knee_queue");
    plat_report_kv(ctx->rep, "cha_group", "%s", cfg.cha_group);
    /* ---- the QUEUE-CHAIN CENSUS's manifest block (ds 2026-09-04 s7.4) ---
     * EVERY EVENT THIS RUN PROGRAMMED, in the spelling perf and the guide
     * use, written into the run's own manifest.  The census reads events
     * whose encodings come from perf's SPR JSON rather than the guide (the
     * M2M tracker family) and events whose CLASS NAMES the guide itself
     * contradicts (the M3UPI BL flow queue), so "which bits did this run
     * actually program" cannot be recovered from the set name alone. */
    plat_report_kv(ctx->rep, "m2m_set", "%s", cfg.m2m_set);
    {
        char b[512]; size_t o = 0;
        for (int i = 0; i < 4; i++)
            o += (size_t)snprintf(b + o, sizeof(b) - o,
                                  "%s%s:0x%02x/0x%04x", i ? ";" : "",
                                  m2ms->ev[i].name, m2ms->ev[i].event,
                                  m2ms->ev[i].umask);
        plat_report_kv(ctx->rep, "m2m_events", "%s", b);
    }
    plat_report_kv(ctx->rep, "upi_set", "%s", cfg.upi_set);
    {
        char b[512]; size_t o = 0;
        int n = upis ? upis->nreq : 0;
        for (int i = 0; i < n; i++)
            o += (size_t)snprintf(b + o, sizeof(b) - o,
                                  "%s%s:0x%02x/0x%04x", i ? ";" : "",
                                  upis->req[i].name, upis->req[i].event,
                                  upis->req[i].umask);
        if (!n) b[0] = '\0';
        plat_report_kv(ctx->rep, "upi_events_requester", "%s", b);
        o = 0;
        n = upis ? upis->nhome : 0;
        for (int i = 0; i < n; i++)
            o += (size_t)snprintf(b + o, sizeof(b) - o,
                                  "%s%s:0x%02x/0x%04x", i ? ";" : "",
                                  upis->home[i].name, upis->home[i].event,
                                  upis->home[i].umask);
        if (!n) b[0] = '\0';
        plat_report_kv(ctx->rep, "upi_events_home", "%s", b);
    }
    plat_report_kv(ctx->rep, "upi_pmu", "%s", upis ? upis->pmu : "none");
    plat_report_kv(ctx->rep, "press_set", "%s", cfg.press_set);
    /* How many pressure cores the TOP rung would open.  The per-cell count is
     * in the row's press_ncpu; this is the pool the cells draw from. */
    plat_report_kv_int(ctx->rep, "press_cpus_opened",
                       cfg.press_sid >= 0 ? nworkers : 0);
    /* WHERE THE ENCODINGS CAME FROM.  Not decoration: the identity gate
     * JUDGES the perf-sourced events, and a later reader has to know that
     * "perf says this event exists" was the whole provenance for four of the
     * five M2M sets (ds s10 item 4). */
    plat_report_kv(ctx->rep, "perf_encoding_source", "%s",
                   "perf list --details on this host, 2026-09-04; M2M "
                   "tracker/wr_tracker/wpq_no_reg_crd are SPR JSON only "
                   "(uncore guide pp.209-274 does not carry them)");
    plat_report_kv(ctx->rep, "chain_points", "%s", cfg.point_names);
    plat_report_kv(ctx->rep, "burst_k_list", "%s",
                   cfg.probe_burst ? cfg.burst_k_s : "");
    plat_report_kv_bool(ctx->rep, "probe_op_burst", cfg.probe_burst);
    /* ds s7.4 asks for `upi_rate_gts` from UPI_RATE_STATUS.  Nothing in this
     * repo can read that register -- there is no PCICFG path to it -- so the
     * key records that rather than a guess, and G-clk uses this run's own
     * first kfclk reading as its reference instead (see the gate). */
    plat_report_kv(ctx->rep, "upi_rate_gts", "%s",
                   "unreadable (no UPI_RATE_STATUS path in this repo); G-clk "
                   "uses the run's own first kfclk rate as its reference");
    if (cfg.probe_burst) {
        /* THE WRAP BUDGET (ds s9 item 19), recorded per k.  The family has
         * 2^m lines and a burst consumes k of them, so the co-run window is
         * capped at family_lines / k BURSTS rather than by time: one
         * --sample-window-s cannot be no-wrap for every k in a list that
         * spans 64x, and a time cap that is right for k = 1 wraps 64 times
         * at k = 64.  The cap is armed for the co-run window only.
         *
         * A run whose SMALLEST k already gives too few bursts to fit a
         * distribution is one the reader should stop here rather than
         * discover in the reducer, so it warns. */
        const uint64_t fl = 1ULL << fam.m;
        char b[512]; size_t o = 0;
        int kmax = 0;
        uint64_t nb_min = (uint64_t)-1;
        for (int i = 0; i < cfg.nburst_k; i++) {
            const uint64_t nb = hbl_burst_plan(fl, cfg.burst_k[i], 0.0, NULL);
            o += (size_t)snprintf(b + o, sizeof(b) - o, "%s%d:%llu",
                                  i ? ";" : "", cfg.burst_k[i],
                                  (unsigned long long)nb);
            if (cfg.burst_k[i] > kmax) kmax = cfg.burst_k[i];
            if (nb < nb_min) nb_min = nb;
        }
        plat_report_kv_int(ctx->rep, "burst_family_lines", (long long)fl);
        plat_report_kv(ctx->rep, "burst_cap_per_k", "%s", b);
        printf("[burst] family %llu lines; per-window burst cap %s\n",
               (unsigned long long)fl, b);
        if (nb_min < 512)
            fprintf(stderr, "[burst] WARNING: k=%d leaves only %llu bursts "
                    "per window before the family repeats. That is a thin "
                    "distribution; shorten the k list or use a larger "
                    "family.\n", kmax, (unsigned long long)nb_min);
    }
    plat_report_kv_int(ctx->rep, "vcore_khz_at_start",
                       (long long)vcore_khz(cfg.victim_cpu));
    plat_report_kv_bool(ctx->rep, "rpq_witness", rpq != NULL);
    plat_report_kv_bool(ctx->rep, "vcore_witness", vcore != NULL);
    plat_report_kv(ctx->rep, "started_utc", "%s", started_utc);
    plat_report_kv(ctx->rep, "finished_utc", "null");
    plat_report_kv_int(ctx->rep, "host_socket", cfg.host_socket);
    plat_report_kv_int(ctx->rep, "host_node", cfg.host_node);
    plat_report_kv_int(ctx->rep, "mem_node", cfg.mem_node);
    /* rsf_bwlat (ds 2026-09-05 s7.4): whose home, whose pressure, what pool. */
    plat_report_kv(ctx->rep, "mem_kind", "%s", cfg.mem_kind);
    plat_report_kv(ctx->rep, "bdf", "%s", cfg.bdf);
    plat_report_kv_int(ctx->rep, "home_socket", cfg.home_socket);
    plat_report_kv(ctx->rep, "home_socket_source", "%s",
                   cfg.mem_hdm ? "pci_numa_node" : "mem_node");
    plat_report_kv_int(ctx->rep, "press_node", cfg.press_node);
    plat_report_kv_int(ctx->rep, "probe_node", cfg.host_node);
    plat_report_kv(ctx->rep, "probe_kind", "%s", cfg.probe_kind_s);
    plat_report_kv(ctx->rep, "pool_cha", "%s", cfg.pool_cha_s);
    plat_report_kv(ctx->rep, "diff_cha_rule", "%s",
                   cfg.diff_cha_req >= 0 ? "explicit" : "X XOR 16");
    plat_report_kv_int(ctx->rep, "pool_windows_requested", cfg.pool_windows);
    plat_report_kv_int(ctx->rep, "victim_cpu", cfg.victim_cpu);
    /* ntw_nail (ds 2026-09-05 s7): the peer's identity, or -1 / none. */
    plat_report_kv_int(ctx->rep, "peer_cpu", cfg.peer_cpu);
    plat_report_kv(ctx->rep, "peer_mode", "%s", cfg.peer_mode_s);
    plat_report_kv_int(ctx->rep, "peer_depth", cfg.peer_depth);
    plat_report_kv_int(ctx->rep, "peer_node",
                       cfg.peer_cpu >= 0 ? hbl_cpu_node(cfg.peer_cpu) : -1);
    plat_report_kv(ctx->rep, "victim_pair_cpus", "%d,%d",
                   vpairs[victim_pair].cpu[0], vpairs[victim_pair].cpu[1]);
    plat_report_kv_int(ctx->rep, "pressure_workers", nworkers);
    plat_report_kv_int(ctx->rep, "pressure_cpu0", workers[0].cpu);
    plat_report_kv(ctx->rep, "targets", "%s", cfg.targets);
    plat_report_kv_int(ctx->rep, "chunk_bytes", (long long)cfg.chunk);
    plat_report_kv_int(ctx->rep, "ws_per_core_bytes", (long long)cfg.ws_per_core_b);
    plat_report_kv_int(ctx->rep, "pressure_ws_bytes",
                       (long long)(cfg.ws_per_core_b * nworkers));
    /* rev 2 (ds s7.4): how the pool was cut, and what each rung's workers
     * actually walked.  Computed here from the same arithmetic the cell uses,
     * so the manifest and the notes cannot disagree. */
    plat_report_kv(ctx->rep, "stripe_split", "%s", cfg.stripe_split);
    plat_report_kv_int(ctx->rep, "pool_bytes",
                       (long long)(cfg.ws_per_core_b * nworkers));
    if (cfg.ladder_mode == HBL_LADDER_THREADS) {
        char sb[HBL_MAX_RUNGS * 32];
        size_t off = 0;
        sb[0] = 0;
        for (int i = 0; i < cfg.nrungs && off < sizeof(sb) - 32; i++) {
            int n = cfg.rung_list[i];
            uint64_t per = cfg.ws_per_core_b;
            if (cfg.stripe_pool) {
                int nn = n > nworkers ? nworkers : n;
                per = nn > 0 ? (cfg.ws_per_core_b * (uint64_t)nworkers) / (uint64_t)nn : 0;
                per -= per % cfg.chunk;
            }
            off += (size_t)snprintf(sb + off, sizeof(sb) - off, "%s%d:%llu",
                                    i ? "," : "", n, (unsigned long long)per);
        }
        plat_report_kv(ctx->rep, "stripe_bytes_by_rung", "%s", sb);
    }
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
    plat_report_kv(ctx->rep, "victim_target", "dram:%d", cfg.mem_node);
    /* E8: the two direction axes, recorded separately, because a run whose
     * manifest says only "wr" cannot be told from one where the OTHER half
     * was the write. */
    plat_report_kv(ctx->rep, "pressure_dir", "%s", cfg.pressure_dir);
    plat_report_kv(ctx->rep, "victim_op", "%s", cfg.victim_op);
    /* ds 2026-09-03 s7.4.  flush_insn and sub_batch_lines describe the wb
     * kernel; they are written for every run so a reader never has to infer
     * "absent means clflush".  pressure_threads duplicates pressure_workers
     * under the name the ds's manifest contract asks for. */
    plat_report_kv(ctx->rep, "flush_insn", "%s", cfg.flush_insn);
    plat_report_kv_int(ctx->rep, "sub_batch_lines",
                       cfg.press_kind == HBL_PRESS_WB ? HBL_VBATCH : 0);
    plat_report_kv_int(ctx->rep, "pressure_threads", nworkers);
    plat_report_kv(ctx->rep, "ceiling_source", "%s", cfg.ceiling_source);
    plat_report_kv_int(ctx->rep, "victim_write_frame_ticks",
                       (int)g_victim.frame);
    plat_report_kv_int(ctx->rep, "pressure_buffer_pa0",
                       (long long)pbuf->chunks[0].phys);
    plat_report_kv_int(ctx->rep, "ring_pa0", (long long)vring->chunks[0].phys);
    plat_report_kv_int(ctx->rep, "pa_disjoint", pa_disjoint);
    plat_report_kv(ctx->rep, "imc_witness", "%s", cfg.imc_witness);
    /* The prefetcher state is part of the measurement, not of the setup: it
     * moves the unpaced ceiling.  msr_1a4_before_run is -1 when the MSR could
     * not be read at all, which is NOT the same as 0 (= all prefetchers on). */
    plat_report_kv(ctx->rep, "prefetch", "%s", cfg.prefetch);
    plat_report_kv_bool(ctx->rep, "pin_freq", cfg.pin_freq);
    plat_report_kv_int(ctx->rep, "msr_1a4_before_run", msr_1a4_before);
    plat_report_kv_int(ctx->rep, "prefetch_disabled_cores", pf_cores);

    /* ---- the THREAD LADDER's manifest keys (ds 2026-09-03 s7.4) --------
     * Written for EVERY run, not only a threads one: "absent means target
     * mode" is exactly the inference a reader should not have to make. */
    plat_report_kv(ctx->rep, "ladder_mode",
                   cfg.ladder_mode == HBL_LADDER_THREADS ? "threads"
                                                         : "target");
    plat_report_kv(ctx->rep, "threads_ladder", "%s", cfg.threads);
    plat_report_kv_dbl(ctx->rep, "ceiling_gib_s", cfg.ceiling_gib_s);
    plat_report_kv(ctx->rep, "probe_op",
                   cfg.vop == HBL_VOP_RD ? "rd" :
                   (cfg.vop == HBL_VOP_NT && cfg.probe_burst) ? "nt_burst" :
                   cfg.vop == HBL_VOP_NT ? "nt" :
                   cfg.vop == HBL_VOP_WRRFO ? "wr_rfo_wb" :
                   (cfg.vop == HBL_VOP_WB ||
                    cfg.vop == HBL_VOP_WB_OLD) ? "wb" : "chase");
    plat_report_kv(ctx->rep, "probe_fence",
                   cfg.vop == HBL_VOP_RD ? "lfence"
                   : cfg.vop == HBL_VOP_CHASE ? "none" : "mfence");
    plat_report_kv(ctx->rep, "probe_throttle",
                   cfg.ladder_mode == HBL_LADDER_THREADS ? "none"
                                                         : "20ms_past_min");
    plat_report_kv_int(ctx->rep, "hist_bin_ns",
                       cfg.ladder_mode == HBL_LADDER_THREADS ? 1 : 0);
    plat_report_kv_int(ctx->rep, "hist_bins",
                       cfg.ladder_mode == HBL_LADDER_THREADS ? HBL_HIST_N : 0);
    plat_report_kv_int(ctx->rep, "raw_points",
                       cfg.ladder_mode == HBL_LADDER_THREADS
                       ? HBL_RAW_POINTS : 0);
    /* raw_decimate_k is chosen PER CELL from that cell's own solo sampling
     * rate, so the manifest records the rule and result.csv the value. */
    plat_report_kv(ctx->rep, "raw_decimate_k",
                   "per-cell: ceil(solo_rate * window_s / %d), in result.csv",
                   HBL_RAW_POINTS);
    plat_report_kv(ctx->rep, "map_in", "%s", cfg.map_in);
    plat_report_kv_int(ctx->rep, "window_pa", (long long)win_pa);
    plat_report_kv_int(ctx->rep, "window_base_cha", window_base_cha);
    plat_report_kv_int(ctx->rep, "probe_cha", probe_cha);
    plat_report_kv_int(ctx->rep, "probe_cha_home", probe_cha_home);
    plat_report_kv_int(ctx->rep, "family_m", fam.m);
    plat_report_kv_int(ctx->rep, "family_m_clamp", cfg.family_m);
    plat_report_kv_int(ctx->rep, "family_m_full", fam.m_full);
    plat_report_kv_int(ctx->rep, "family_npivot", fam.npivot);
    plat_report_kv_int(ctx->rep, "family_lines",
                       cfg.ladder_mode == HBL_LADDER_THREADS
                       ? (long long)(1LL << fam.m) : 0);
    plat_report_kv_int(ctx->rep, "purity_sampled", purity_n);
    plat_report_kv_int(ctx->rep, "purity_ok", purity_ok);
    plat_report_kv_int(ctx->rep, "purity_wrong", purity_wrong);
    plat_report_kv_int(ctx->rep, "purity_unresolved", purity_unres);
    /* rsf_bwlat (ds 2026-09-05 s7.4): X on the home side and the requester
     * side under the ds's names, the diff arm's Y, and the pool's census. */
    const uint64_t pool_lines_v = g_npool ? ((uint64_t)g_npool << g_pool_m) : 0;
    const uint64_t pool_cha_bytes_v = pool_lines_v * HBL_LINE;
    plat_report_kv_int(ctx->rep, "cha_x", probe_cha_home);
    plat_report_kv_int(ctx->rep, "cha_x_req", probe_cha);
    plat_report_kv_int(ctx->rep, "cha_y", cha_y);
    plat_report_kv_int(ctx->rep, "pool_target_cha", pool_target_cha);
    plat_report_kv_int(ctx->rep, "pool_windows", g_npool);
    plat_report_kv_int(ctx->rep, "pool_m", g_npool ? (int)g_pool_m : 0);
    plat_report_kv_int(ctx->rep, "pool_lines", (long long)pool_lines_v);
    plat_report_kv_int(ctx->rep, "pool_cha_bytes", (long long)pool_cha_bytes_v);
    plat_report_kv_int(ctx->rep, "pool_purity_sampled", pool_pur_n);
    plat_report_kv_int(ctx->rep, "pool_purity_ok", pool_pur_ok);
    plat_report_kv_int(ctx->rep, "pool_purity_wrong", pool_pur_wrong);
    plat_report_kv_int(ctx->rep, "pool_purity_unresolved", pool_pur_unres);
    {
        /* one entry per window: pa:home_base_cha:requester_cha */
        char pb[HBL_POOL_MAX_WIN * 40];
        size_t o = 0;
        pb[0] = '\0';
        for (int w = 0; w < g_npool && o < sizeof(pb) - 40; w++)
            o += (size_t)snprintf(pb + o, sizeof(pb) - o, "%s0x%llx:%d:%d",
                                  w ? ";" : "", (unsigned long long)g_pool[w].pa,
                                  g_pool[w].base_cha, g_pool[w].rs_cha);
        plat_report_kv(ctx->rep, "pool_window_list", "%s", pb);
        /* the diff arm's requester-side CHA, when every window agreed */
        int cyr = -1;
        for (int w = 0; w < g_npool; w++) {
            if (w == 0) cyr = g_pool[w].rs_cha;
            else if (g_pool[w].rs_cha != cyr) cyr = -2;
        }
        plat_report_kv_int(ctx->rep, "cha_y_req",
                           cfg.pool_cha == HBL_POOL_DIFF ? cyr : -1);
    }
    plat_report_kv_int(ctx->rep, "cha_tid", cfg.cha_tid_probe);
    plat_report_kv_int(ctx->rep, "cha_active_s0",
                       tor ? plat_cha_sampler_nactive(tor, 0) : 0);
    plat_report_kv_int(ctx->rep, "cha_active_s1",
                       tor ? plat_cha_sampler_nactive(tor, 1) : 0);
    {
        /* G-press's "the manifest records the cpu numbers": the full pool in
         * release order, so a rung's press_cpus_active column can be checked
         * against the pool it was taken from. */
        char pool[1024];
        size_t off = 0;
        for (int i = 0; i < nworkers && off < sizeof(pool) - 8; i++)
            off += (size_t)snprintf(pool + off, sizeof(pool) - off, "%s%d",
                                    i ? ";" : "", workers[i].cpu);
        plat_report_kv(ctx->rep, "pressure_cpus_pool", "%s", pool);
    }
    {
        /* THE MAP'S IDENTITY.  A table is only valid for the boot it was
         * measured on, so the file's digest and this boot's id both go in;
         * a reader that finds them disagreeing with the mapping census must
         * discard the run rather than re-derive the slice. */
        char sha[80] = "";
        if (cfg.map_in && cfg.map_in[0]) {
            /* FNV-1a over the file's bytes.  Not a cryptographic digest and
             * not meant to be: it answers "is this the same table file", and
             * doing it in C rather than through a shell keeps the manifest
             * from depending on which coreutils are installed. */
            FILE *mf = fopen(cfg.map_in, "rb");
            if (mf) {
                uint64_t h = 1469598103934665603ULL;
                int c;
                while ((c = fgetc(mf)) != EOF)
                    h = (h ^ (uint64_t)(unsigned char)c) * 1099511628211ULL;
                fclose(mf);
                snprintf(sha, sizeof sha, "fnv1a:%016llx",
                         (unsigned long long)h);
            } else {
                snprintf(sha, sizeof sha, "unreadable");
            }
        }
        char boot[80] = "";
        FILE *bp = fopen("/proc/sys/kernel/random/boot_id", "r");
        if (bp) { if (!fgets(boot, sizeof boot, bp)) boot[0] = '\0'; fclose(bp); }
        for (char *q = sha; *q; q++) if (*q == '\n') *q = '\0';
        for (char *q = boot; *q; q++) if (*q == '\n') *q = '\0';
        plat_report_kv(ctx->rep, "map_sha", "%s", sha);
        plat_report_kv(ctx->rep, "boot_id", "%s", boot);
    }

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
    env.m2m = m2m;
    env.rpq = rpq;
    env.upi_r = upi_r;
    env.upi_h = upi_h;
    env.vcore = vcore;
    env.ipool = have_pool ? &ipool : NULL;
    env.tor = tor;
    env.order_index = 0;
    snprintf(env.run_id, sizeof(env.run_id), "%s", run_id);
    env.window         = window;
    env.top_rung = 0;
    for (int i = 0; i < cfg.nrungs; i++)
        if (cfg.rung_list[i] > env.top_rung) env.top_rung = cfg.rung_list[i];
    env.fam            = fam;
    env.probe_cha      = probe_cha;
    env.probe_cha_home = probe_cha_home;
    env.cha_tid        = cfg.cha_tid_probe;
    env.purity_n       = purity_n;
    env.purity_ok      = purity_ok;
    env.cha_y          = cha_y;
    env.pool_lines     = pool_lines_v;
    env.pool_cha_bytes = pool_cha_bytes_v;
    /* The control group: every ACTIVE box except X, per socket.  Taken as an
     * id LIST rather than a count -- a quiet slice stays in the control (its
     * zeros are a measurement), an absent one is not in the list at all. */
    for (int sk = 0; sk < PLAT_CHA_SAMPLER_MAX_SOCKETS; sk++) {
        env.cha_nids[sk] = tor ? plat_cha_sampler_active_list(
                                     tor, sk, env.cha_ids[sk],
                                     PLAT_CHA_SAMPLER_MAX_CHA) : 0;
    }
    printf("[cha] active boxes: socket 0 = %d, socket 1 = %d\n",
           env.cha_nids[0], env.cha_nids[1]);

    /* ---- the sweep (plan section 7) -------------------------------------- */
    int consec_fail = 0;
    int sweep_rc = 0;

    const int ncells = cfg.ladder_mode == HBL_LADDER_THREADS ? cfg.nrungs
                                                            : cfg.ntargets;
    /* THE BURST PROBE ADDS AN INNER AXIS (ds 2026-09-04 s3 item 4, s7.1):
     * one window, one row and one histogram per k.  It is run as one CELL per
     * (rung, k) rather than as k windows inside one cell -- which is what the
     * ds's s7.2 sketch describes -- and the reason is that every gate in
     * run_target_cell() reads the window it just closed.  Sharing one cell's
     * solo baseline, press_only window and per-CHA difference across eleven
     * windows would leave ten of the eleven rows gated on a window that is
     * not theirs.  The cost is the extra solo passes: at the ds's k list and
     * rung list that is 297 cells for the two burst runs, which the thread
     * ladder's measured 6.3 s per cell puts inside the half hour the ds
     * budgets.  The row is unchanged either way -- burst_k and burst_count
     * are per row, and the histogram file name carries .k<k>. */
    const int nk = cfg.probe_burst ? cfg.nburst_k : 1;
    for (int rep = 1; rep <= cfg.reps; rep++) {
        int ascending = (rep % 2 == 1);
        for (int ti = 0; ti < ncells; ti++) {
            int idx = ascending ? ti : ncells - 1 - ti;
            for (int ki = 0; ki < nk; ki++) {
            env.order_index++;
            env.burst_k = cfg.probe_burst ? cfg.burst_k[ki] : -1;
            double tgt;
            if (cfg.ladder_mode == HBL_LADDER_THREADS) {
                env.rung = cfg.rung_list[idx];
                tgt = -2.0;              /* unused; the CSV writes -2 itself */
            } else {
                env.rung = e_unused_rung(&env);
                tgt = cfg.target_list[idx];
            }
            int rc = run_target_cell(&env, tgt, rep);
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
    if (g_peer.mode != HBL_PEER_NONE) {
        g_peer.quit = 1;
        g_peer.stop = 1;
        g_peer.go = 1;
        pthread_join(g_peer.thr, NULL);
    }
    if (tor) plat_cha_sampler_stop(tor);
    /* The iMC boxes carry TWO handles here (bw_imc's CAS pair, bw_imc_queue's
     * RPQ quad) = six events on four counters, so the kernel rotates them and
     * plat_imc_snap() scales the counts back up.  Below 1.0 the CAS and RPQ
     * columns are ESTIMATES; the M2M box is a different PMU with its own four
     * counters and does not rotate. */
    if (imc) plat_report_kv_dbl(ctx->rep, "imc_mux_frac", bw_imc_mux_frac(imc));
    /* G-clk's reference, so a reader can convert this run's UPI occupancies
     * without re-deriving it from the CLOCKTICKS column. */
    plat_report_kv_dbl(ctx->rep, "upi_kfclk_ghz_ref", env.upi_kfclk_ref * 1e-9);
    if (rpq) bw_imc_queue_close(rpq);
    if (m2m) plat_imc_close(m2m);
    if (upi_r) plat_imc_close(upi_r);
    if (upi_h) plat_imc_close(upi_h);
    if (have_pool) { hi_interf_park(&ipool); hi_interf_stop(&ipool); }
    if (ibuf) bw_free(ibuf);
    /* The 1 GiB page goes back to the pool the device walker also draws from
     * (ds s9 item 5): this probe borrows one and never changes nr_hugepages. */
    if (window) bw_free(window);
    for (int w = 0; w < g_npool; w++)
        if (g_pool_buf[w]) { bw_free(g_pool_buf[w]); g_pool_buf[w] = NULL; }
    free(g_victim.hist); g_victim.hist = NULL;
    free(g_victim.raw);  g_victim.raw  = NULL;
    free(g_victim.hist_rfo); g_victim.hist_rfo = NULL;
    free(g_victim.hist_wb);  g_victim.hist_wb  = NULL;
    if (vcore) bw_vcore_close(vcore);
    unfreeze_pmon();
    if (sweep_rc == 0)
        printf("[sweep] done: %d cells\n", env.order_index);

out:
    utc_now(finished_utc, sizeof(finished_utc));
    plat_report_kv(ctx->rep, "finished_utc", "%s", finished_utc);
    if (cfg.pin_uncore) pin_uncore(0);
    return exp_finish(ctx);
}
