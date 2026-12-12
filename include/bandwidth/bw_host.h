/**
 * File: include/bandwidth/bw_host.h
 * Author: Peichen Guo
 * Description:
 *   Host-side actors for the bandwidth harness: multi-threaded streaming
 *   workers (the DRAM / HDM controls and the "host reads a device-held line"
 *   case), plus the coherence setup states that put a line in a known state
 *   before the measured stream.
 *
 *   Every worker pins itself and then frequency-ramps. An unramped core sits
 *   at 800 MHz and turns a bandwidth number into a downclock measurement.
 */
#ifndef __BW_HOST_H__
#define __BW_HOST_H__

#include <stdint.h>
#include "traffic_generator.h"
#include "bandwidth/bw_alloc.h"

/* ---- Setup states ------------------------------------------------------- */
/*  none              nothing is established; stream over whatever state exists.
 *                    The ONLY setup that never opens the FPGA BAR, which is
 *                    what makes a host actor safe to co-run against a separate
 *                    device-actor process (bw_contention.py): two processes
 *                    driving the one TGEN task FSM would collide.
 *  cold              device+host caches purged; every line starts in I
 *  dcoh_warm         one untimed device pass with the measured hint, so the
 *                    DCOH holds the working set (survives TGEN soft reset —
 *                    that only resets the task FSM)
 *  dcoh_warm:<hint>  the same warm pass, but with an EXPLICIT read hint
 *                    (nc | shared | owned) instead of the measured one. This
 *                    is what makes the DCOH-hit ("hmc") source measurable
 *                    under `nc`: RdCurr never allocates, so a plain dcoh_warm
 *                    under an `nc` measurement warms nothing and the row
 *                    silently degrades into the cold-DRAM row. Warm with
 *                    `shared`, measure with `nc`, and the rate/witness pair
 *                    then describes a real HMC hit
 *                    (source-located-curves plan §6 H2).
 *  host_dirty:C      a pinned core on CPU C stores to every line (leaves M in
 *                    that core's L2 while the set fits — the core-forward
 *                    source, replan corner A1)
 *  host_shared:C     a pinned core on CPU C loads every line (leaves E, or S
 *                    once a second agent reads it — corner A3)
 *  host_llc:C        a pinned core on CPU C flushes the window, loads every
 *                    line (-> E in its own L2), then CLDEMOTEs every line so
 *                    the copy is pushed out to the shared L3 and the core
 *                    keeps nothing. That is the CLEAN-LLC source: the Cohet
 *                    §VI-A-4 "LLC hit" placement, and the clean counterpart of
 *                    host_dirty_evict's LLC-M. CLDEMOTE is architecturally a
 *                    HINT, so the row is only believable with its witness:
 *                    src_clean must read llc_s/llc_e ~ 1 and sf ~ 0. If sf
 *                    stays ~ 1 the demote did not take on this part and the
 *                    row must be renamed, not reinterpreted.
 *  host_dirty_evict:C
 *                    dirty from CPU C, then that same core reads a private
 *                    scratch buffer several times its L2 so the dirty lines
 *                    are evicted into the LLC. Ends LLC-M with NO core copy —
 *                    the CHA-direct source (corner A4). The scratch read is
 *                    what makes this different from host_dirty; without it an
 *                    8 MiB "dirty" set is a ~25 % core-M / ~75 % LLC-M mixture
 *                    and the two service paths cannot be told apart.
 *  host_dirty_shard:k:c0,c1,...
 *                    k cores each own a DISJOINT set of 1 KiB blocks, round
 *                    robin, and dirty only their own blocks. This is the
 *                    forward-capacity lever (corner A2): the working set is
 *                    held constant and only the number of cores that can
 *                    answer a snoop changes. 1 KiB blocks (not per-line
 *                    striding) because the open-loop window is ~160 ops
 *                    ≈ 10 KiB in flight, so ~10 distinct cores are hit
 *                    concurrently; stride-k touching would use 1/k of the L2
 *                    sets and conflict-evict instead.
 *                    NOT a capacity lever — see host_dirty_split.
 *  host_dirty_split:k:c0,c1,...
 *                    k cores each own one CONTIGUOUS slice of the window and
 *                    dirty only their own slice. This is the CAPACITY lever:
 *                    the core-M source grows to k x L2 instead of 1 x L2.
 *
 *                    Why a second split policy rather than reusing the shard
 *                    one: this part's L2 is 2 MiB / 16-way = 2048 sets, so the
 *                    set index repeats every 128 KiB. Under 1 KiB round robin
 *                    core i only ever touches 2048/k of those sets, and it
 *                    holds window/k bytes in them — window/128Ki lines per
 *                    set, which is EXACTLY what one core walking the whole
 *                    window puts in every set. Round-robin sharding therefore
 *                    buys zero aggregate residency; it only spreads the snoop
 *                    responses. A contiguous slice >= 128 KiB covers all 2048
 *                    sets uniformly, so k cores really do hold k x 2 MiB.
 *  host_clean_split:k:c0,c1,...
 *                    the clean-E counterpart of host_dirty_split: k cores each
 *                    own one CONTIGUOUS slice, and each ends holding its own
 *                    slice CLEAN and SOLE (flush the slice, then load it, so
 *                    the load grants E rather than S). The E twin of a k x L2
 *                    core-M source, and the only multi-holder clean-private
 *                    mode there is -- host_llc_split places into the SHARED L3
 *                    with no core copy at all, and host_shared_multi gives
 *                    every line k sharers, so neither is a substitute.
 *
 *                    Each worker flushes ONLY its own slice. There is no
 *                    barrier between holder threads, so a whole-range flush
 *                    per worker would invalidate the slices its peers had
 *                    already loaded and the sole-clean-copy premise would
 *                    collapse into a race.
 *  host_llc_split:k:c0,c1,...
 *                    the host_llc placement (flush, load, CLDEMOTE) run by k
 *                    cores over disjoint contiguous slices. The L3 is SHARED,
 *                    so unlike host_dirty_split this does not raise capacity —
 *                    it shortens the placement, which matters because a clean
 *                    L3 line has no owner defending it and the placement
 *                    starts eroding the moment it lands.
 *  host_shared_multi:c0,c1,...
 *                    EVERY listed core loads EVERY line, so each line ends
 *                    with k sharers (corner A8 / the write fan-out lever).
 *                    Note the contrast with the two splits: a split divides
 *                    the set k ways, multi replicates it k ways.
 *
 * CAPACITY CAP (@cap_bytes). A setup places its lines in a named structure of
 * finite size. When the window is larger than that structure, the placement
 * has two possible meanings and they are NOT the same measurement:
 *
 *   cap off  — touch the whole window. The head is evicted by the tail, so the
 *              corner degrades into "whatever survived", and the curve's knee
 *              is the failure of the placement. This is what every run before
 *              2026-08-10 did.
 *   cap on   — touch only the first @cap_bytes and CLFLUSH the rest, so the
 *              window is exactly "prefix in the named structure, suffix in I".
 *              The head is never sacrificed to the tail.
 *
 * Cap-on is the default. It makes the corner a KNOWN MIXTURE rather than an
 * unknown one, and the mixture is falsifiable: the device's per-op DRAM-CAS
 * witness must read about 1 - cap/window, and the rate must interpolate
 * between this row's plateau and the matching cold-DRAM row. Neither check is
 * available when the placement is allowed to fail on its own.
 *
 * The tail flush is not optional bookkeeping. In --repeat-with-setup (cold
 * curve) mode each point is R x (re-establish, one measured pass), and an
 * allocating hint leaves the previous pass's copy in the DCOH. An untouched
 * tail would therefore be served from the device cache — a stale hit on
 * exactly the region the cap created.
 *
 * @window_bytes mirrors bw_dev_cfg_t.window_bytes (0 = whole buffer) and every
 * setup honours it. This matters beyond bookkeeping: a 1 MiB corner is
 * allocated at 2 MiB (below that the allocator falls back to 4 KiB pages and
 * the PA scatters), and 2 MiB is exactly this part's L2 size — so touching the
 * whole allocation would self-evict the very lines the corner is about. Touch
 * the window, not the allocation.
 *
 * @cap_bytes: 0 = the structure's own capacity (see bw_hold_auto_cap),
 * BW_CAP_OFF = never cap, anything else = that many bytes.
 *
 * On success *@out_holder is either NULL (nothing to keep alive) or a live
 * holder the caller MUST pass to bw_holder_stop() once the measurement and its
 * matched IDLE window are both over.
 */
typedef struct bw_holder bw_holder_t;

/* @cap_bytes sentinel: place the whole window, however big it is. */
#define BW_CAP_OFF  UINT64_MAX

int bw_setup_state(tgen_handle_t *h, const bw_buf_t *buf, const char *setup,
                   uint8_t measure_hint4, uint64_t window_bytes,
                   uint64_t cap_bytes, bw_holder_t **out_holder);

/* Validate a setup string without touching hardware (used by the CLI parser
 * and the offline selftest). Returns 0 if bw_setup_state would accept it. */
int bw_setup_valid(const char *setup);

/* What bw_setup_state WOULD place for this (setup, window, cap) triple, with
 * no hardware and no threads — so an operator can see the cap before paying for
 * a sweep, and --dry-run can print it. Returns -1 for a setup that places
 * nothing through a holder (none / cold / dcoh_warm) or that does not parse. */
int bw_setup_placed_preview(const char *setup, uint64_t window_bytes,
                            uint64_t cap_bytes, uint64_t *out_placed,
                            int *out_ncpus);

/* ---- Holder threads ------------------------------------------------------ */
/*
 * WHY A HOLDER EXISTS AT ALL. The original setup path spawned a thread, touched
 * the lines, and joined it immediately. The core then went idle for the whole
 * measured stream, and the PCU dropped it to 800 MHz within milliseconds. A
 * downclocked holder does not merely mis-report its own speed — it answers
 * snoops slowly, so its forwarded data arrives at DRAM-class latency and the
 * corner silently stops measuring a core forward. That is the bug behind the
 * 277↔398 Mops/s bimodality in the historical host_M_dirty cell.
 *
 * So each holder thread pins itself, ramps, touches its slice, publishes
 * "established", and then stays alive spinning on a REGISTER-ONLY dependent
 * ALU chain until stopped. Register-only is the point: it holds the P-state
 * without issuing a single memory reference, so the holder contributes no
 * coherence traffic of its own to the window it is standing in. It also never
 * re-touches the working set — a re-touch would pull back lines the measured
 * actor had just snooped away and quietly change the state under test.
 *
 * The holder is kept alive across the matched IDLE window too, so its (zero)
 * memory traffic cancels in NET = WORK - IDLE by construction.
 */
typedef enum {
    BW_HOLD_DIRTY = 0,        /* store -> M                                  */
    BW_HOLD_SHARED,           /* load  -> E (S once another agent reads)     */
    BW_HOLD_DIRTY_EVICT,      /* store -> M, then self-evict L2 -> LLC-M     */
    BW_HOLD_LLC,              /* load  -> E, then CLDEMOTE  -> LLC clean     */
} bw_hold_mode_t;

#define BW_HOLD_MAX_CPUS 64

/* How a k-core holder set divides the window between its cores. */
typedef enum {
    BW_SPLIT_NONE = 0,        /* every core touches every line (replicate)   */
    BW_SPLIT_RR1K,            /* round-robin 1 KiB blocks — snoop fan-out    */
    BW_SPLIT_CONTIG,          /* one contiguous slice each — capacity        */
} bw_split_t;

typedef struct {
    bw_hold_mode_t mode;
    int      cpus[BW_HOLD_MAX_CPUS];
    int      ncpus;
    bw_split_t split;
    uint64_t window_bytes;    /* 0 = whole buffer                            */
    uint64_t cap_bytes;       /* 0 = auto, BW_CAP_OFF = none, else N bytes   */
    uint64_t evict_bytes;     /* DIRTY_EVICT scratch size; 0 = default 8 MiB */
} bw_hold_cfg_t;

/* Capacity of the structure @mode places into, for @ncpus cores under @split.
 * Exposed so the CLI can print the cap it is about to apply and the sweep can
 * be checked offline. Returns BW_CAP_OFF for a mode with no finite target. */
uint64_t bw_hold_auto_cap(bw_hold_mode_t mode, int ncpus, bw_split_t split);

/* Establish the state and KEEP the cores pinned, ramped and busy.
 * Returns NULL on failure. Blocks until every core reports established. */
bw_holder_t *bw_holder_start(const bw_buf_t *buf, const bw_hold_cfg_t *cfg);

/* Bytes of the window this holder actually placed — the capped prefix. The
 * rest of the window was CLFLUSHed and is Invalid everywhere. 0 if @h is NULL.
 * Every published rate needs this beside it: without it a capped row's number
 * cannot be told apart from an uncapped one at the same window size. */
uint64_t bw_holder_placed_bytes(const bw_holder_t *h);

/* Stop and join every holder thread. NULL-safe. */
void bw_holder_stop(bw_holder_t *h);

/* Re-establish the state on the SAME live holder threads, without tearing the
 * cores down and re-ramping them. This is what --repeat-with-setup needs: a
 * consuming corner has to be rebuilt between passes, and paying a multi-second
 * frequency ramp per repeat would dominate the measurement. Returns 0 on
 * success. NULL-safe (returns 0). */
int bw_holder_reestablish(bw_holder_t *h);

/* Invalidate every line of a host buffer and retire the flushes.  This is the
 * host-only Path2 initial-state operation: it occurs before the demand
 * bracket, never uses the FPGA, and is intentionally separate from the
 * repeated holder rebuild used by Path1. */
int bw_host_invalidate(const bw_buf_t *buf);

/* ---- Host streaming workers --------------------------------------------- */

/* ---- Cold-pass counter windows (ds 2026-09-11-cold-read-window §5.1) ------
 *
 * One WINDOWED cold round is four segments, in this order, every round:
 *
 *   boundary 0 | FLUSH      release CLFLUSHOPT, every worker fences, barrier
 *   boundary 1 | FLUSH_TAIL idle cold_settle_us; nobody touches the set
 *   boundary 2 | READ       release ONE pass, every worker done, barrier
 *   boundary 3 | READ_TAIL  idle cold_read_drain_us
 *   boundary 4   (end of round)
 *
 * Every boundary sits between two barriers, so ALL workers are parked while
 * the caller's @cold_edge runs there. That is the property the ds asks for: a
 * counter switched on box by box never sees a worker that has already started
 * the next segment. The hook's own time is recorded per boundary (@edge_s)
 * and is outside every segment, so it lands in no rate.
 *
 * WHY PER ROUND. The unwindowed loop counts across flush AND read. A read
 * window has to open again after each round's flush and settle, or it is the
 * old wall bracket under a new name (ds §5.1, the bold line). */
enum {
    BW_COLD_SEG_FLUSH      = 0,
    BW_COLD_SEG_FLUSH_TAIL = 1,
    BW_COLD_SEG_READ       = 2,
    BW_COLD_SEG_READ_TAIL  = 3,
    BW_COLD_NSEG           = 4,
};
#define BW_COLD_NBOUND (BW_COLD_NSEG + 1)

/* One round, as the conductor saw it. Times are seconds since the stream's
 * t0 (CLOCK_MONOTONIC). seg_t0 is the release (or the start of the idle gap),
 * seg_t1 the barrier (or the end of the gap). */
typedef struct {
    uint64_t round;                   /* 0-based within its kind             */
    int      idle;                    /* 0 = WORK round, 1 = IDLE replay      */
    double   seg_t0[BW_COLD_NSEG];
    double   seg_t1[BW_COLD_NSEG];
    double   edge_s[BW_COLD_NBOUND];  /* time inside @cold_edge at boundary k */
    uint64_t read_blocks;             /* 4 KiB blocks the READ segment
                                       * completed, all workers; 0 on IDLE    */
    int      settle_us;               /* the FLUSH_TAIL / READ_TAIL lengths   */
    int      drain_us;                /* this round actually asked for        */
} bw_cold_round_t;

typedef struct {
    int      nthreads;
    const int *cpus;      /* nthreads entries                              */
    int      is_write;
    int      use_nt;      /* non-temporal stores (bypass caches)           */
    /* Bytes of NT stores between SFENCEs.  Zero means the historical 4 KiB
     * cadence.  This is deliberately a byte cadence rather than a block
     * count: the experiment records and compares the architectural operation
     * (a 64 B line store), not an implementation detail of this walker. */
    uint64_t nt_fence_bytes;
    int nt_payload_bytes; /* 0/64 = full line; 32 = low half, stride still 64 */
    int      duration_ms;
    int      cold_pass;   /* 1 = flush-then-ONE-pass rounds (see below)    */
    int      cold_settle_us; /* cold_pass: idle gap after the flush barrier */
    /* WARM-PASS ROUNDS. The twin of cold_pass, and the difference is phase
     * (A). cold_pass has every worker CLFLUSH its own slice, so the source is
     * memory. warm_pass instead calls @round_setup, which re-establishes a
     * HOLDER state on cores the workers do not own, so the source is another
     * core's cache -- and phase (C), the single timed pass, is unchanged.
     * Rounds exist because such a corner is CONSUMED by the very pass that
     * measures it: an M line read by another core is left in S, so pass 2
     * would measure a different state under pass 1's name.
     *
     * The loop lives HERE and not in the caller because every bw_host_stream()
     * call spawns and joins its own workers, and each worker must
     * bw_pin_and_ramp() -- the PCU takes seconds to grant the top P-state. R
     * calls would be R ramps, and the number would describe the clock climbing
     * rather than the corner. */
    int      warm_pass;
    uint64_t warm_rounds;        /* timed passes to run; must be >= 1       */
    int      warm_warmup_ms;     /* untimed, discarded (round_setup, pass)
                                  * rounds first: the package serves the
                                  * first seconds at a low core/uncore clock,
                                  * so a short cell from idle otherwise
                                  * measures the ramp. 0 = none.           */
    int    (*round_setup)(void *ctx);  /* untimed, between passes; 0 = ok   */
    void    *round_setup_ctx;
    /* Where the conducting parent thread spins, or 0 to let it pick.
     *
     * It has to be sayable. The automatic pick takes the lowest-numbered core
     * of the workers' own package that is not a worker -- fine when the rest
     * of the package is idle, WRONG the moment another actor owns those cores.
     * A cross-core corner is exactly that case: 16 issuers and 16 holders fill
     * one 32-core socket, so the automatic pick lands the hot polling loop on
     * a HOLDER, the one core whose job is to answer the issuers' snoops.
     *
     * Off-package is the cheap answer and the symmetric one: the parent then
     * adds about one interconnect crossing to each pass boundary (~0.1 % of a
     * 300 us pass) and perturbs neither actor, and it can be the SAME core for
     * a near-holder and a far-holder cell, which an on-package pick cannot.
     * A worker cpu is refused rather than silently re-picked.
     *
     * 0 rather than -1 for "auto" so a zeroed cfg keeps the old behaviour;
     * cpu 0 is never a sensible conductor on this machine anyway (it is the
     * boot cpu and carries the kernel's timers). */
    int      cond_cpu_want;
    /* Called immediately before (begin=1) and after (begin=0) each timed
     * pass, so the caller can bracket a counter around THAT PASS ONLY. The
     * re-establish is real DRAM-touching work -- the holder stores to every
     * line -- and a single bracket around the whole loop would charge R
     * rounds of the holder's own writes to the stream's CAS/op, which is
     * precisely the location witness these corners exist to provide. */
    void   (*round_mark)(void *ctx, int begin);
    void    *round_mark_ctx;
    /* Called ONCE, on the parent, after every worker has pinned and ramped and
     * before the first measured byte -- so a caller that brackets a counter
     * around the whole call can re-zero it here instead.
     *
     * It exists because bw_pin_and_ramp() is not quiet. The ramp is a LOAD
     * loop (that is how it raises the P-state), so a per-cpu counter opened
     * before the stream carries ~50 k of the ramp's own retired loads per
     * worker. That is invisible in a long hot cell and dominant in a short
     * one: a 10-round warm cell read 850 k MEM_LOAD_L3_HIT_RETIRED.XSNP_NONE
     * and a 160-round cell read the SAME 850 k, which is the signature of a
     * fixed offset rather than a property of the stream. The reported window
     * (@wall_seconds) already starts after the ramp; this makes the counters
     * agree with it. */
    void   (*ready_mark)(void *ctx);
    void    *ready_mark_ctx;
    /* Walk only the first @window_bytes of the buffer (0 = whole buffer).
     * Mirrors bw_dev_cfg_t.window_bytes, and exists for the same reason: a
     * sub-2-MiB working set must still be ALLOCATED at a hugepage (or the PA
     * scatters), so the walked set has to be separated from the allocation.
     * Must be a multiple of the 4 KiB walk block. */
    uint64_t window_bytes;
    /* SHARE the window instead of splitting it. Default (0): the window is
     * cut into nthreads consecutive slices and each thread streams its own
     * slice -- the aggregate footprint is the window. 1: every thread
     * streams the WHOLE window, starting at its own rotation
     * (t * blocks / nthreads) so the threads are spread around it. The
     * per-thread footprint is then the window, and the aggregate is one copy
     * in any shared level plus one per core in the private levels.
     *
     * This is the only way an N-core measurement can show the shared LLC as
     * a level: with private slices, N x L2 already exceeds the LLC before
     * the slices leave L2 (ws_hierarchy ds §3.3). Past the LLC capacity the
     * same mode is WRONG -- a thread lagging another by less than an L2 finds
     * the leader's lines in the leader's L2 or in the LLC (convoy), and the
     * aggregate rate inflates -- so callers switch back to split slices
     * there. Refused with cold_pass / warm_pass: those flush or rebuild per
     * slice and would flush every worker's copy of the same lines. */
    int      share_window;
    /* ---- the WINDOWED cold loop (ds 2026-09-11-cold-read-window) ---------
     * Any of the fields below switches cold_pass to the windowed loop: the
     * four segments of bw_cold_round_t, @cold_edge at each boundary, one
     * @cold_round record per round, and the optional drain / warm-up / IDLE
     * replay. With all of them zero the cold loop is the historical one,
     * byte for byte, so every earlier caller and archived row keeps its
     * meaning (ds §8 "保留旧调用者行为"). */
    int      cold_read_drain_us; /* idle gap after the READ barrier, before
                                  * the next round's flush                  */
    int      cold_warmup_ms;     /* discarded rounds first: the same loop,
                                  * no hooks, nothing counted or recorded   */
    /* After the WORK rounds, the same number of IDLE rounds with the SAME
     * hooks (idle = 1): the workers stay pinned, ramped and parked on the
     * phase line and never touch the set, and each segment is held for its
     * WORK mean (flush / read spin on the clock, the tails sleep). This is
     * the ds §4 "same boundaries and duration" IDLE -- including the hook's
     * own cost, which is why it cannot be a sleep after the call returns. */
    int      cold_idle_replay;
    void   (*cold_edge)(void *ctx, int boundary, int idle, uint64_t round);
    void   (*cold_round)(void *ctx, const bw_cold_round_t *r);
    void    *cold_ctx;
    /* PAIRED ROUNDS (ds §4 B2). With cold_alt_on, every ODD round -- warm-up,
     * WORK and IDLE alike -- uses cold_alt_settle_us / cold_alt_drain_us in
     * place of cold_settle_us / cold_read_drain_us, and its bw_cold_round_t
     * says which values it used. One process then measures both values, and
     * whatever is fixed for the life of the process cancels in the
     * difference. The caller's counter hook splits its accumulators by the
     * same parity (bw_cw_set_paired). */
    int      cold_alt_on;
    int      cold_alt_settle_us;
    int      cold_alt_drain_us;
} bw_host_cfg_t;

typedef struct {
    uint64_t bytes_done; /* addressed line bytes; partial NT payload is counted by caller */
    double   seconds;     /* MEASURED time the rate is computed against    */
    double   wall_seconds;/* the whole call, flush phases included         */
    /* warm_pass: the MEASURED rounds end to end -- every rebuild and every
     * timed pass, and nothing else. @wall_seconds cannot serve as that frame
     * because it starts before the discard warm-up, so on a cell with a 3 s
     * warm-up and a 0.4 s measurement it is 8x the span the row's ops belong
     * to and any duty derived from it is meaningless. Equal to @wall_seconds
     * in every other mode, where there is no warm-up to exclude. */
    double   meas_wall_seconds;
    uint64_t rounds;      /* cold/warm_pass: timed passes completed; else 0 */
    /* cold_pass: total untimed flush time. warm_pass: total untimed
     * RE-ESTABLISH time -- the same slot, because it is the same thing, the
     * untimed half of a round. A warm cell's flush_seconds is therefore how
     * long the holder took to rebuild the state R times, not a flush. */
    double   flush_seconds;
    /* cold/warm_pass: each worker's OWN busy time summed over the read phases.
     * @seconds is barrier-to-barrier and therefore paced by the SLOWEST
     * worker every round, while a barrier-free stream lets a fast worker run
     * ahead. busy_mean/busy_max quantify exactly that gap: skew =
     * busy_mean / seconds, and a skew well under 1 says the thread count, not
     * the memory path, is setting the rate. Without this a lockstep
     * instrument silently reports straggler skew as a bandwidth limit. */
    double   busy_mean_s;
    double   busy_min_s;
    double   busy_max_s;
    /* cold/warm_pass: where the spin-waiting conductor was parked, or -1 if every
     * cpu was a worker. -1 means one worker shared its core with the parent
     * for the whole run and that cell's rate is a lower bound — the case at a
     * thread count equal to the socket's core count. */
    int      cond_cpu;
    int      nthreads;
    /* ---- the windowed cold loop only; zero otherwise ----------------------
     * @seconds is still the READ segments alone and @flush_seconds the rest
     * of the measured rounds (flush + both tails + hook time), so the old
     * notes keep their meaning; the split below is what the windowed row
     * reports. @meas_wall_seconds ends at the last WORK round -- the IDLE
     * replay is outside it and has its own @idle_wall_s. */
    int      cold_windowed;
    double   cold_seg_s[BW_COLD_NSEG]; /* WORK rounds, summed per segment    */
    double   cold_edge_s;              /* WORK rounds, summed hook time      */
    uint64_t cold_blocks_per_round;    /* what one READ segment must finish  */
    uint64_t cold_short_rounds;        /* WORK READ segments that did not    */
    uint64_t cold_warmup_rounds;
    double   cold_warmup_s;
    uint64_t idle_rounds;
    double   idle_seg_s[BW_COLD_NSEG];
    double   idle_edge_s;
    double   idle_wall_s;
} bw_host_res_t;

/**
 * bw_host_stream - N pinned threads stream over disjoint slices of @buf for
 * @duration_ms, then report the bytes actually completed.
 *
 * Slices are whole-chunk-aware so no thread straddles a physical boundary in
 * a way that changes its NUMA locality. Each thread counts only whole 4 KiB
 * blocks it finished, so a partial final pass is never over-counted.
 *
 * THREE MODES, AND THE DIFFERENCE IS WHAT THE NUMBER MEANS.
 *
 *   default (cold_pass = 0)
 *       Each worker re-reads its slice in a loop for the whole window. A
 *       working set that fits in cache is therefore served BY CACHE after the
 *       first pass: at 2 threads a 2-4 MiB window reads ~280 GiB/s, which is
 *       L2 bandwidth with no memory content whatsoever, and HDM and DRAM are
 *       indistinguishable there because neither is being touched
 *       (log/bw_hdm_v1, hdm_access.md §1). Use this only when the working set
 *       is several times the LLC.
 *
 *   cold_pass = 1
 *       Rounds of (A) every worker CLFLUSHOPTs its own slice, (B) a barrier,
 *       (C) every worker walks its slice EXACTLY ONCE. Only (C) is inside
 *       @seconds, so every measured byte is fetched from memory — the media
 *       rate at that working-set size, at any size. The flush phase is real
 *       work and it is reported separately in @flush_seconds; @wall_seconds
 *       covers both, and is what a matched ambient window must use.
 *
 *       READS and WRITES are both supported, and (C) differs between them.
 *       For a read, (C) is the load pass. For a write, (C) is the store pass
 *       FOLLOWED BY a CLFLUSHOPT+SFENCE of the same slice, because a cacheable
 *       store to a flushed line is an RFO: it fetches the line and leaves it
 *       dirty in cache, so timing the store loop alone would measure the read
 *       leg and charge the actual memory write to the untimed flush phase.
 *       With the write-back inside, a cacheable-write cell times the full
 *       round trip its store implies — one line in, one line out. Note what
 *       that means for the units: @bytes_done counts bytes STORED, while a
 *       cacheable write moves about twice that across the memory bus. The
 *       --nt arm has no RFO and nothing dirty to write back, so the same cell
 *       shape brackets the ownership traffic from the other side.
 *
 *   warm_pass = 1
 *       Rounds of (A) the caller's @round_setup re-establishes a holder state
 *       on cores these workers do not own, (B) a barrier, (C) every worker
 *       walks its slice EXACTLY ONCE. Same phase (C) as cold_pass, opposite
 *       phase (A): cold_pass empties the caches so the source is MEMORY,
 *       warm_pass fills another core's cache so the source is THAT CORE.
 *
 *       ONE pass per round is not a tuning choice, it is the whole point. A
 *       cross-core read consumes the state it measures -- an M line read by
 *       another core is left in S, and the second pass would then be an
 *       ordinary shared-line read reported under the M corner's name. So the
 *       count of rounds, not a wall budget, sets the length: @warm_rounds
 *       passes, each preceded by its own rebuild, with @round_mark bracketing
 *       the pass alone. @flush_seconds carries the rebuild time.
 *
 *       Cost of the instrument, to state beside its numbers: the timed section
 *       brackets one barrier release and the slowest worker's finish, so a
 *       pass much shorter than ~50 us is barrier-dominated and reads LOW.
 *       @rounds and @seconds give the per-pass time, so the caller can check.
 *
 *       @cold_settle_us inserts an idle gap between the flush barrier and the
 *       start of the timed pass, and it is a CONTROL rather than a tuning
 *       knob. CLFLUSHOPT is posted: SFENCE retires the instructions, it does
 *       not prove the uncore has finished the invalidations, and the flush
 *       phase is measurably not idle at the memory controller (256 MiB /
 *       16 threads / socket-1 DRAM: ~0.7 read-CAS per flushed line, and on a
 *       remote-homed row ~1.5 write-CAS per line as the in-memory directory is
 *       written back). If any of that drain leaked into the timed pass the
 *       rate would read low, so the check is to raise the gap and see whether
 *       the rate moves. Charged to @flush_seconds, never to @seconds.
 *
 * Returns 0 on success.
 */
int bw_host_stream(const bw_buf_t *buf, const bw_host_cfg_t *cfg,
                   bw_host_res_t *out);

/* Default CPU list: the first @n physical cores of @socket (skips SMT
 * siblings). Fills @out (caller-allocated, >= n). Returns count filled. */
int bw_host_default_cpus(int socket, int n, int *out);

#endif /* __BW_HOST_H__ */
