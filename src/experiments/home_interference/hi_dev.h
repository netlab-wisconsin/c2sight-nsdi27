/**
 * File: src/experiments/home_interference/hi_dev.h
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Description:
 *   The DEVICE as the ldir_sf_busy probe (ds 2026-08-21-ldir-sf-busy §3.2,
 *   §8.5; plan 2026-08-23-ldir-sf-busy-device-rows Task 4).  Port 1 of the
 *   traffic generator walks a walker family -- the 2^k lines of CHA X's
 *   set-half 0, solved by plat_walk_solve_band() on the run's own 1 GiB
 *   window -- under TGEN_MODE_SERIALIZE, so its throughput IS its inverse
 *   latency; a host thread pinned off the holder socket samples BSTAT,
 *   publishes the device's cursor for the holder pool (block = cumulative
 *   port-1 AR fires / ring_block, monotone across laps, exactly as
 *   hi_list_walk_pass() counts it) and turns the windows into latency samples.
 *   Port 0 can walk a second family (the device pressure's arena) under
 *   pressure wrap at a Mop/s cap.
 *
 *   v2 GIVES PORT 0 THREE FREEDOMS AND ONE JOB MORE (ds 2026-08-21-ldir-sf-busy
 *   §3.4, §8.5; plan 2026-08-24-...-victim-owner Task 3).  Its HINT, its
 *   family's (mask, val) and its k are now the caller's -- `alloc.dev(victim)`
 *   walks a K = 32 band packed 64 lines to a set with RdOwn, while the
 *   `cleanevict` control walks the whole set-half with RdShared, and those are
 *   two different cells rather than two spellings of one.  It also PUBLISHES A
 *   CURSOR now, so a second holder pool can keep the arena M in front of the
 *   device (`fwd.dev`), and it reports its own op count so G14 has a
 *   denominator.
 *
 *   AND PORT 1 IS OPTIONAL (@p1_on).  On a HOST probe row the measured read is
 *   a host thread's chase and the device is only the pressure, so port 1 is
 *   left unarmed.  Whether the RTL accepts a half-armed START_BOTH is a
 *   hardware question, answered by tests/smoke/tgen_p0_only_test -- read its
 *   `[answer]` line before assuming either path.
 *
 *   TWO FACTS THE SHAPE RESTS ON:
 *     - walk.m == k.  The walker's code looks at the low m bits, so a ring of
 *       exactly 2^k lines needs the family TRUNCATED to its first k masks
 *       (any subset of the kernel is still a sub-coset of the bucket).
 *     - TIMES = 2^24 - 2^k.  cnt is 24 bits and the golden model is defined
 *       below 2^24; a whole number of laps keeps the ACC check on-model.
 *
 *   Everything here is host-attached DRAM only: target_hdm = 0, d2h_bypass =
 *   0, and hi_dev_window() refuses a window that overlaps the HDM node.
 */
#ifndef HI_DEV_H
#define HI_DEV_H
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include "bandwidth/bw_alloc.h"
#include "device/traffic_generator.h"
#include "platform/plat_addr_map.h"
#include "platform/plat_walk.h"
#include "hi_interf.h"

#define HI_DEV_WIN_MIN_OPS   64u          /* merge BSTAT windows until this many port-1 ops: one sample */
#define HI_DEV_PS_PER_CYCLE  (1000000000000ULL / TGEN_TIMER_HZ)   /* 2500 ps at 400 MHz */
#define HI_DEV_CNT_LIMIT     (1u << TGEN_WALK_CNT_W)              /* golden is defined below this */
#define HI_DEV_SAMPLE_TMO_MS 200u

typedef struct {
    /* device */
    tgen_handle_t    h;
    int              opened;
    uint64_t         walk_id, bitstream_ts;
    /* window: one 1 GiB page; the buffer belongs to the caller */
    uint64_t         win_pa, win_va;
    plat_addr_map_t  map;              /* the loaded map REBASED onto win_pa (Task 2)   */
    /* families. port 1 = the probe ring, port 0 = the alloc.dev arena (k0 == 0: unused).
     * w*.m is ALREADY truncated to k* -- see the header note above. */
    plat_walk_t      w1, w0;
    int              k1, k0;
    int              m1_full, m0_full;
    int              hint1;            /* TGEN_HINT_RD_NC or TGEN_HINT_RD_SHARED (the row) */
    int              hint0;            /* port 0's CXL.cache intent: RD_OWNED / RD_SHARED  */
    uint64_t         ring_block;       /* entries per block = the cursor quantum           */
    uint64_t         arena_block;      /* the same, for port 0's arena (0 = no cursor)     */
    /* per-phase command, written by the caller before hi_dev_start() */
    int              poll_cpu;
    _Atomic uint64_t *cur_block;       /* published monotone block, like g_cur_block       */
    const hi_interf_pool_t *holder;    /* NULL on solo / recovery                          */
    double           warmup_s, dur_s;  /* samples before warmup_s are dropped               */
    int              p0_on;            /* 1: arm port 0 (the pressure arena, pressure wrap)     */
    int              p1_on;            /* 1: arm port 1 (the ring).  0 = PORT-0-ONLY: a host row */
    double           p0_mops;          /* port 0's rate cap when armed; 0 = unpaced             */
    /* THE ARENA'S PORT AND MODE (ds 2026-08-25-device-tracked-driver §3.3).
     * The arena family ALWAYS lives in w0 / k0 / hint0 -- G7, G-P, the CLST
     * span and the pin-overlap check all read it there -- and only the LEG it
     * is launched on and the mode word change.  (0, 0) is v2.1's exact
     * behaviour: port 0, TGEN_MODE_PRESSURE, TIMES = 2^k0, mops = p0_mops.
     * arena_port = 1 needs p1_on = 0: the ring and the arena cannot share
     * port 1, and hi_dev_fn() refuses the pair before launch.  Under
     * arena_serialize the rate cap is ignored (closed loop: one request in
     * flight, the rate IS the inverse hit latency) and TIMES = 2^24 - 2^k0,
     * so the engine STOPS BY ITSELF after ~2 s -- @arena_ran_out records it. */
    int              arena_port;       /* 0 (default) or 1                                   */
    int              arena_serialize;  /* 0 = TGEN_MODE_PRESSURE (default), 1 = TGEN_MODE_SERIALIZE */
    int              arena_ran_out;    /* the arena leg reached TASK_SUCCESS before STOP_BOTH  */
    /* fwd.dev only (ds §3.3): port 0's own block cursor, published for a
     * SECOND holder pool that keeps the arena M in front of the device.  Same
     * contract as @cur_block -- counted, monotone across laps, never modulo. */
    _Atomic uint64_t *cur0_block;
    const hi_interf_pool_t *press_holder;   /* NULL unless fwd.dev            */
    /* results of the last phase */
    uint64_t        *samp_ps;          /* latency samples, ps; owned by hi_dev_open()       */
    uint64_t         nsamp, ndrop, nmax;
    int              buf_full;
    uint64_t         p1_ops, late_blocks, final_block;
    /* G15, the mirror of @late_blocks one pool over: port 0 entered a block the
     * pressure holder had not finished writing, so some of the device's reads
     * found the arena line clean and made the snoop filter forward nothing. */
    uint64_t         press_late_blocks;
    /* G14's denominator: port 0's AR fires INSIDE the measurement window, and
     * that window's length.  The cumulative counter cannot serve -- it includes
     * the warm-up, where the rate is not the rate under test. */
    uint64_t         p0_ops_win;
    double           p0_win_s;
    /* THE SAME OPS OVER THE TIME PORT 0 WAS ACTUALLY ISSUING, which under
     * `serialize` is a different number from @p0_win_s and is the only one of
     * the two that is a LATENCY.  A serialize leg has a finite TIMES
     * (2^24 - 2^k) and @arena_ran_out records that it reached it; the probe
     * holds the window open for `window_s + HI_WALK_SLACK_S` = 6 s, so the
     * engine can sit idle for most of it.
     *
     * MEASURED, log/ldir_sf_busy/mixture_20260826_0319 (the run this field was
     * added for): 14.95 M ops over a 6.000 s window read 2.49 Mop/s =
     * 401 ns/op, while the same cell's warm-up delivered 1.82 M ops in 0.300 s
     * = 164 ns/op.  The device was HITTING; the window average was diluted by
     * a 3.5 s idle tail, and G22 called a resident family non-resident.
     *
     * This is the wall time between the window opening and the LAST BSTAT
     * window in which port 0's AR-fire counter advanced.  It is NOT a
     * forgiveness for stalls: a device that stops mid-window without reaching
     * TASK_SUCCESS leaves @arena_ran_out at 0, and the caller must keep using
     * @p0_win_s there -- the gap IS the measurement in that case. */
    double           p0_busy_s;
    uint64_t         nwin, jumps2, win_max_ops;   /* poller diagnostics: windows, cursor jumps >= 2 blocks, largest window in ops */
    double           win_max_s;
    _Atomic uint64_t p0_ops;           /* cumulative port-0 AR fires: press_lines_now()     */
    double           t_cmd, t0, t1;    /* launch, window open, window close (CLOCK_MONOTONIC s) */
    tgen_batch_result_t res;
    int              ran_out;          /* port 1 finished TIMES before STOP_BOTH            */
    int              walk_acc_ok;      /* G12 second half: 1 ok, 0 mismatch, -1 off-model   */
    uint64_t         hw_acc1, golden_acc1;
    int              walk_p0_cnt_ok;   /* port 0 (alloc.dev): cnt == req_counter mod 2^24 (+ ACC when on-model) */
    uint64_t         hw_acc0, p0_ops_total;
    /* thread */
    pthread_t        thr;
    volatile int     done, pin_err;
    volatile int     stopping;         /* set just before STOP_BOTH: the window is over */
    uint32_t         hw_cnt0;          /* port 0's trio cnt after the run (diagnostic) */
} hi_dev_t;

/* open the device: tgen_open, the ID gate (§A.3 rule 1), TIMESTAMP, disarm both banks.
 * @samp_max sizes the sample buffer.  -1 on any refusal (reason on stderr). */
int      hi_dev_open(hi_dev_t *d, const char *bdf, int poll_cpu, uint64_t samp_max);
/* bind the window: ONE 1 GiB hugepage (hp_bytes == BW_HP_1G, nchunks == 1), proven outside
 * @hdm_node's PA ranges (bw_buf_pa_within_node == 0), and rebase @map onto it. */
int      hi_dev_window(hi_dev_t *d, const bw_buf_t *win, const plat_addr_map_t *map, int hdm_node);
/* solve (cha, set_mask, set_val) for @port, verify every 2^m address, truncate m to @k
 * (refuse when 2^k > 2^m_full), dump to @lf.  -1 on refusal. */
int      hi_dev_family(hi_dev_t *d, int port, int cha, uint32_t set_mask, uint32_t set_val,
                       int k, FILE *lf);
/* VA of the i-th ring/arena line (i is taken mod 2^k). */
uint64_t hi_dev_va(const hi_dev_t *d, int port, uint32_t i);
/* fill @out[0..2^k1) with the ring's VAs in walker order -- the holder's list and G7's sample set */
long     hi_dev_ring_list(const hi_dev_t *d, volatile uint64_t **out, long max);
/* G12 first half for @port's family: bank readback (driver), SHADOW_FREE 2^k-1, SHADOW_STEP 32.
 * Runs the family through PORT 1's bank whichever port it is for (see blind spot 3).
 * 0 = all equal; -1 = mismatch (details in @lf: k, golden, hw, xor). Issues NO AXI. */
int      hi_dev_shadow(hi_dev_t *d, int port, FILE *lf);
/* one phase: spawn the poll thread pinned to poll_cpu; it launches (port 1 SERIALIZE,
 * port 0 PRESSURE when p0_mops > 0), samples BSTAT, publishes the cursor, and at
 * t_cmd + warmup_s + dur_s issues STOP_BOTH, waits, reads the trio back, sets done = 1. */
int      hi_dev_start(hi_dev_t *d);
/* join the phase's thread. 0 ok, -1 when the thread reported an error. */
int      hi_dev_wait(hi_dev_t *d);
/* flush the device's copies -- idempotent, call at cell end.
 * REQUIRED whenever either port took a line in S or E (ds §9 item 6): a device
 * copy left behind makes the NEXT cell's holder pay a link round trip on its
 * first write, and that round trip lands in the rung-0 baseline. */
int      hi_dev_flush(hi_dev_t *d);
/* disarm + close; safe to call twice and from a signal handler path */
void     hi_dev_close(hi_dev_t *d);

/* ---- pure helpers, pinned by tests/unit/hi_dev_test.c ------------------------------ */
/* (1<<24) - (1<<k): the longest TIMES that is both on-model and a whole number of laps */
uint32_t hi_dev_times(int k);
/* The block a COUNTED cursor is in: @fires / @block, monotone across laps and
 * NEVER taken modulo -- hi_interf.h's list-mode contract, and what makes
 * hi_ahead_admit() and the late-block tests correct once the ring wraps.
 * @block == 0 means "this port publishes no cursor" and answers 0. */
uint64_t hi_dev_block_of(uint64_t fires, uint64_t block);
/* merge consecutive BSTAT windows (@cycles[i], @p1[i] = that window's port-1 AR fires)
 * into samples of >= @min_ops ops each: sample = cycles*HI_DEV_PS_PER_CYCLE/ops.
 * Windows with p1 == 0 are folded into the next.  Returns the sample count written. */
long     hi_dev_merge(const uint64_t *cycles, const uint64_t *p1, int nwin,
                      uint32_t min_ops, uint64_t *out_ps, long max);

/* (1<<24) - (1<<k): the longest TIMES that is both on-model (cnt is 24 bits)
 * and a whole number of laps.  One macro, used by hi_dev_times() and the
 * arena inline below, so the two cannot drift. */
#define HI_DEV_TIMES_FULL(k) ((1u << TGEN_WALK_CNT_W) - (1u << (k)))
/* TIMES for the arena leg: under pressure wrap TIMES is the ACTIVE-SET SIZE
 * (one lap, the engine wraps); under serialize it is a request count, so it
 * is the longest on-model run.  Pure; pinned by tests/unit/hi_arena_test.c. */
static inline uint32_t hi_dev_arena_times(int serialize, int k)
{
    return serialize ? HI_DEV_TIMES_FULL(k) : (1u << k);
}
#endif
