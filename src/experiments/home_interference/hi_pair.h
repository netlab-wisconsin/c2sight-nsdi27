/**
 * File: src/experiments/home_interference/hi_pair.h
 * Author: Peichen Guo
 * Description:
 *   The PAIRED pressure pool: a bandwidth generator whose traffic is
 *   cache-to-cache forwarding, not memory reads.
 *   Design spec: doc/specs/2026-08-20-path1-l2-forward-bwlat-ds.zh.md §3.4.
 *
 *   WHY IT EXISTS.  path1 v3 measures what a probe pays to read a line that
 *   lives in ANOTHER core's L2, as a function of how much of that same traffic
 *   the rest of the socket is already doing.  The x axis therefore has to be
 *   forwarding bandwidth.  Neither generator the repo already owns produces
 *   it:
 *     - the streaming pressure workers (hip_worker_fn in home_interf_probe.c,
 *       and their donor in host_hdm_bw_lat_probe.c) read COLD memory, which
 *       loads the home and the memory controller instead of the snoop path;
 *     - a worker looping over a small resident working set forwards nothing
 *       after its first pass -- every later read is its OWN L1/L2 hit, which
 *       is the exact mistake path1 v1/v2 made (log.md §0).
 *
 *   THE SHAPE.  One PAIR is two cores and two buffers:
 *
 *       holder core  --writes--> buffer A        (RFO, line ends M in its L2)
 *       consumer core --reads--> buffer B        (each line: one HitM forward)
 *                     ... both finish, the buffers swap ...
 *
 *   So every line, every round trip, costs exactly one cross-core forward
 *   (the consumer's read) plus one invalidation (the holder's next write of
 *   it).  Double-buffering is what keeps both cores busy: the holder fills the
 *   buffer the consumer is not reading.
 *
 *   WHO SETS THE RATE.  The CONSUMER is wave-paced, exactly like the streaming
 *   pool -- one @chunk_bytes chunk per wave, one global deadline per wave, so
 *   `target_gib_s` means the same thing here as it does there.  The holder is
 *   NOT paced: it is blocked by the handshake, so it delivers exactly the
 *   traffic the consumers consume and no more.  Rung 0 therefore parks both
 *   sides, and the pool's own achieved rate is the consumers' bytes over the
 *   window.
 *
 *   TWO INVARIANTS, BOTH COUNTED AT RUN TIME.
 *
 *   1. A CONSUMER NEVER READS A BUFFER THE HOLDER IS STILL WRITING.  The
 *      holder stamps a per-pair generation number into offset 0 of every line
 *      before it publishes the buffer, and the consumer compares every line
 *      against the first one it read in that pass.  A torn pass -- lines from
 *      two generations -- means the handshake let both sides into one buffer,
 *      and it shows up as counts.torn_lines > 0 rather than as a plausible
 *      number.  tests/unit/hi_pair_test.c pins it.
 *   2. TEARDOWN IS go=0 FIRST, THEN stop=1, and every handshake spin exits on
 *      both.  Same rule and same reason as hi_interf.h invariant 2: the
 *      holder's "wait until the consumer drains" spin would otherwise never
 *      end once the consumers parked, and the join would hang.
 *
 *   Per-cell use, matching hi_interf's: start -> release(target) -> (the probe
 *   walks) -> park -> snap -> ... -> stop.  Counters are cleared by release
 *   and are stable once park returned 0; snapping twice around a window and
 *   subtracting gives that window's own work.
 *
 *   WHAT main() OWES THIS POOL: when cfg->pin_freq is set, the same
 *   host_timer_calibrate() (plat_timer.h) that hi_interf needs, because
 *   plat_cpu_pin_and_ramp() judges its own P-state against the TSC.
 *
 *   THE `shared` SHAPE (ldir_bw_lat, doc/specs/2026-08-21-ldir-bwlat-ds.zh.md
 *   §3.4), selected by cfg.shared_extent != NULL.  Same consumers, same
 *   pacing, same counters -- ONLY THE ADDRESS SOURCE CHANGES: each touch is
 *   a random line of the PROBE's lead window [cur+1, cur+Wa], picked with
 *   hi_window_pick_inwin(cur+1, Wa, ...), and the pair-holders are NOT
 *   started -- the probe's main holder pool (hi_interf, redirty mode) is the
 *   party that keeps those lines M.  A consumer is a load (press_op rd) or a
 *   byte store at +HI_STORE_OFF (press_op wr: an RFO that never touches the
 *   chase pointer at offset 0).  Each consumer marks every line it touches in
 *   its own ring bitmap (hi_cover.h) and one RETIRE thread, pinned on
 *   cfg.cover_cpu, counts the union for block c the moment the probe enters
 *   c -- that is press_cover.  Invariant 1's generation stamp does not apply
 *   (nothing is published); invariant 2 applies to the retire thread too.
 */
#ifndef HI_PAIR_H
#define HI_PAIR_H

#include <stdatomic.h>
#include <stdint.h>

/* Per buffer, per pair.  256 KiB is half the 512 KiB per-core L2 on this
 * part, so the holder's buffer and the consumer's buffer together are one L2
 * -- big enough that the pass is not dominated by the handshake, small enough
 * that the holder's copy is still resident when the consumer asks for it. */
#define HI_PAIR_BUF_BYTES  (256ull << 10)

typedef struct {
    int          npairs;
    /* npairs cpu ids each, caller-owned, must outlive the pool.  They must
     * name distinct physical cores: an SMT sibling shares its L2 with the
     * other thread, so a pair placed on one core's two threads forwards
     * nothing -- the consumer's read is an L2 hit. */
    const int   *consumer_cpus;
    const int   *holder_cpus;
    /* npairs * 2 * buf_bytes of arena, caller-owned.  It must not overlap the
     * probe's extent or the interferer's region: this pool is the x axis, and
     * an overlap would put its traffic on the measured lines. */
    char        *arena;
    /* ---- THE LIST ARENA (ldir_sf_busy ds §3.4) --------------------------
     * The same 2 x npairs buffers, but cut out of an ADDRESS LIST instead of
     * a contiguous run.  EXACTLY ONE of @arena and @arena_lines may be given;
     * hp_cfg_bad() refuses both and neither.
     *
     * WHY THE PAIR POOL NEEDS ONE.  The sfb rows aim every request at ONE CHA
     * slice, so the pressure's lines are the ones hi_lists_enum() picked by
     * their PA->CHA hash -- scattered over tens of hugepages, and not a
     * contiguous buffer any more.  Pair i's two buffers are then entries
     * [2i*bl, (2i+1)*bl) and [(2i+1)*bl, (2i+2)*bl) of the list, where
     * bl = @buf_bytes / 64.
     *
     * @arena_count SHORT OF 2 x npairs x bl IS REFUSED, not wrapped: a wrapped
     * list would put two pairs on one line, and those reads would be plain
     * LLC hits instead of the cache-to-cache forwards the x axis counts. */
    volatile uint64_t *const *arena_lines;
    uint64_t     arena_count;     /* entries in @arena_lines                */
    uint64_t     buf_bytes;       /* per buffer; multiple of chunk_bytes    */
    uint64_t     chunk_bytes;     /* the consumer's pacing unit             */
    int          pin_freq;        /* 1 = pin+ramp (rig); 0 = bare pin (test) */
    /* ---- the `shared` shape (ldir ds §3.4); all zero/NULL = pair mode ---- */
    char                   *shared_extent;   /* the probe's extent base       */
    uint64_t                shared_blocks;   /* its length in 2 MiB blocks    */
    uint64_t                shared_wa;       /* lead window [cur+1, cur+wa]   */
    const _Atomic uint64_t *shared_cur;      /* the probe's cursor            */
    /* The retire thread's cpu.  REQUIRED in shared mode (-1 is refused):
     * without it press_cover cannot be reported and ds §5 G4 cannot be
     * judged.  Ignored in pair mode.  In shared mode arena / buf_bytes are
     * unused and may be NULL / 0.
     *
     * holder_cpus IN SHARED MODE: optional, and when given those cpus get
     * SPINNER threads that only park -- never a store, never a handshake.
     * They exist to keep the ACTIVE-CORE POPULATION identical to pair mode:
     * measured 2026-08-21 (ldir_bw_lat smoke vs unrel re-run), leaving the 8
     * pair-holder cores idle let the probe core turbo ~15 % higher (ramp
     * floor 21 vs 25 ns) and moved a 67 ns forward by 2.3 ns at rung 0 with
     * no pressure at all.  A rung-0 comparison across the two modes is only
     * meaningful with the same cores awake. */
    int                     cover_cpu;
} hi_pair_cfg_t;

typedef struct {
    uint64_t consumer_lines;   /* lines READ, summed over the consumers     */
    uint64_t holder_lines;     /* lines WRITTEN, summed over the holders    */
    uint64_t fills;            /* buffers published, summed over holders    */
    uint64_t passes;           /* buffers drained, summed over consumers    */
    /* Nanoseconds the consumers spent waiting for a buffer, summed over the
     * consumers.  Divide by npairs * window_ns for the stall FRACTION: it is
     * the witness that the holders keep up, and a rung whose stall fraction
     * is large is one where the x axis is set by the holders, not by the
     * commanded rate. */
    uint64_t consumer_stall_ns;
    uint64_t holder_stall_ns;  /* the mirror: holders waiting on consumers  */
    /* Invariant 1's counter.  MUST be 0.  Non-zero means a consumer saw
     * lines from two generations in one pass, i.e. it read a buffer the
     * holder was still writing. */
    uint64_t torn_lines;
    /* shared mode only; all 0 in pair mode (which IS ds §5 G4's "unrel == 0"). */
    uint64_t cover_lines;      /* distinct lines touched, summed over retired blocks */
    uint64_t cover_blocks;     /* blocks retired by the retire thread            */
    uint64_t shared_skipped;   /* draws with an empty window (probe at the end) */
} hi_pair_counts_t;

struct hi_pair_ctl;
struct hi_pair_worker;
struct hi_pair_slot;

/* Complete so a caller can declare one by value, but a live pool must never
 * be COPIED OR MOVED -- every thread holds &pool.cfg.  Pass it by pointer. */
typedef struct {
    hi_pair_cfg_t          cfg;    /* shallow copy; the caller keeps owning
                                    * the cpu lists and the arena           */
    struct hi_pair_ctl    *ctl;
    struct hi_pair_worker *w;      /* nthr: consumers, then holders (pair) or
                                    * the one retire thread (shared)        */
    struct hi_pair_slot   *slot;   /* 2 * npairs handshake flags (pair)     */
    uint64_t             **bms;    /* shared: npairs cover bitmaps          */
    int                    npairs;
    int                    nthr;   /* pair: 2*npairs; shared: npairs + 1
                                    * (+ npairs spinners with holder_cpus) */
    int                    shared;
    int                    running;
} hi_pair_pool_t;

/* Spawn 2 * npairs threads, all PARKED, and return 0.  Returns -1 (nothing
 * running, nothing allocated) on a bad config, an allocation or
 * pthread_create failure, or -- with cfg->pin_freq -- if any thread failed to
 * pin.  With pin_freq every thread also ramps to its top P-state before
 * reporting ready, which takes up to ~6 s for the pool. */
int  hi_pair_start(hi_pair_pool_t *p, const hi_pair_cfg_t *cfg);

/* Clear the counters, reset the handshake, and release the pool for one cell.
 * target_gib_s < 0 = unpaced consumers, == 0 = stay parked (BOTH sides: the
 * holders are blocked by the handshake and produce nothing on their own),
 * > 0 = wave-paced at that aggregate consumer rate.  Must be called with the
 * threads parked. */
void hi_pair_release(hi_pair_pool_t *p, double target_gib_s);

/* hi_pair_release() with the consumer's OPERATION: write = 0 -> loads
 * (press_op rd), 1 -> a byte store at +HI_STORE_OFF FOLLOWED BY the stamp read
 * (press_op wr).  hi_pair_release(p, t) is hi_pair_release2(p, t, 0).
 *
 * @write NOW APPLIES IN PAIR MODE TOO (ldir_sf_busy ds §14.3).  It used to be
 * a shared-mode-only knob, and the pin pool is why it is not any more: a pin
 * line has to stay M IN ONE CORE so that its snoop-filter entry survives and
 * is refreshed on every touch.  A consumer that only READS the holder's M line
 * turns it into a two-core S line, and a two-core S line leaves the snoop
 * filter for the LLC ([Z24]'s rule, log/sf_ed_td/) -- which is exactly the way
 * the pool would stop pinning the ways it was built to pin.
 *
 * THE ORDER INSIDE ONE LINE IS STORE-THEN-READ AND IT IS NOT INTERCHANGEABLE,
 * for the same reason: reading offset 0 first would demote the line to S
 * before the store ever ran.  hp_write_chunk*() carries that order. */
void hi_pair_release2(hi_pair_pool_t *p, double target_gib_s, int write);

/* Drop go and wait (up to 5 s) for every thread to return to its park spin.
 * 0 = parked (counters stable), -1 = timeout, also reported on stderr. */
int  hi_pair_park(hi_pair_pool_t *p);

/* Join every thread and free the pool.  Idempotent.  See invariant 2. */
void hi_pair_stop(hi_pair_pool_t *p);

/* Sum the per-thread counters into *out.  Safe to call while the pool runs --
 * each counter is a single aligned u64 written by its owning thread -- but
 * only STABLE once park returned 0. */
void hi_pair_snap(hi_pair_pool_t *p, hi_pair_counts_t *out);

/**
 * hi_pair_set_arena - re-aim a LIST-ARENA pool at another list.
 *
 * The sfb rows spawn this pool ONCE -- pinning and frequency-ramping a dozen
 * threads costs seconds -- and then run a cell per (rep, rung, pass, cha_rel).
 * What changes between cells is WHICH list the pressure walks: `same` aims at
 * CHA X, `diff` at the control CHA Y. So the pool is re-pointed rather than
 * restarted, and the two cells then differ in the addresses and in nothing
 * else -- not in thread identity, not in P-state, not in warm-up.
 *
 * MUST BE CALLED WHILE THE POOL IS PARKED. The workers read w->lbuf[] with no
 * lock; re-pointing a running pool would tear a buffer pointer under a
 * consumer mid-chunk.
 *
 * @lines/@count: the new list. @count is refused when it is short of
 *                2 x npairs x (buf_bytes / 64), for hi_pair.h's reason above.
 *
 * Returns 0, or -1 on a bad argument or a pool that is not in list mode.
 */
int hi_pair_set_arena(hi_pair_pool_t *p, volatile uint64_t *const *lines,
                      uint64_t count);

#endif
