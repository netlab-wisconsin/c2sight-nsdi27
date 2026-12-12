/**
 * File: include/bandwidth/bw_tgen.h
 * Author: Peichen Guo
 * Description:
 *   Device-initiated (CXL.cache D2H) stream engine for the bandwidth harness.
 *
 *   Measurement frames — keep these apart, they answer different questions:
 *     * HARDWARE frame: sum of TGEN_LAST_TASK_DONE[63:32] over all tasks,
 *       in 400 MHz PLD cycles. This is engine BUSY time only; it excludes the
 *       host's inter-task requeue gap. It is the honest device service rate.
 *     * WALL frame: host CLOCK_MONOTONIC across the whole stream, gaps
 *       included. duty = hw_seconds / wall_seconds shows how much of the run
 *       the engine was actually working.
 *
 *   The engine reports TASK_SUCCESS only after resp_counter == TIMES (it
 *   drains every response in ENG_WAIT_RESP first), so on success
 *   completed_ops == sum(TIMES) exactly — a hardware numerator, not a
 *   software loop count.
 *
 *   SAFETY — target_hdm (a{r,w}user[5]). The bit must be 1 for a PA inside the
 *   device's HDM range and 0 outside it; misdriving it wedges the DCOH MSHR
 *   and needs a power cycle (not even a CXL reset recovers). This engine
 *   forwards cfg->target_hdm verbatim and does NOT check it, because it cannot
 *   — it has the PAs but not the HDM window. The caller owns the invariant:
 *   bw_run derives the bit from bw_buf_pa_within_node() on the discovered HDM
 *   node and refuses a buffer it cannot prove is wholly inside or wholly
 *   outside. Never set this field from a CLI flag a typo can flip.
 *
 *   SAFETY — d2h_bypass (a{r,w}user[4], "device bias"). Same shape, different
 *   failure mode: a wrong bit 7 does not wedge anything, it silently produces
 *   a meaningless row (bit 7 on a host-attached PA has no defined meaning) or
 *   leaves device-bias residue in the DCOH that can corrupt HDM coherency once
 *   the host touches the range (Intel R-Tile CXL IP User Guide §2.2.2.3, p20).
 *   So it rides the SAME proof as target_hdm — bw_run sets it only after
 *   bw_buf_pa_within_node() has passed — and the caller owes one more duty
 *   this engine cannot discharge: tgen_ext_flush_dev() AFTER the run, on every
 *   path including the failing ones. bw_run does that from its out: unwind.
 */
#ifndef __BW_TGEN_H__
#define __BW_TGEN_H__

#include <stdint.h>
#include "traffic_generator.h"
#include "bandwidth/bw_alloc.h"

/* Chaining strategy between consecutive TGEN tasks. */
typedef enum {
    BW_CHAIN_SAFE   = 0,  /* wait for done, then launch next (simple)      */
    BW_CHAIN_QUEUED = 1,  /* keep one task queued in the 4-deep cmd FIFO   */
} bw_chain_t;

typedef struct {
    uint64_t completed_ops;   /* == sum(TIMES) on success                  */
    uint64_t issued_ops;      /* == completed on success                   */
    uint64_t fpga_cycles;     /* sum of last_task_cycles (engine busy)     */
    double   wall_ns;         /* first launch -> last ack                  */
    int      ntasks;
    int      cycles_ovfl;     /* any task saturated its 32-bit cycle count */
    int      err;             /* 0 ok; >0 tgen status; -110 timeout; -1 io */

    /* ---- in-fabric batch stats, cumulative over the whole stream --------
     * Armed once after this engine's own reset and shuttered at the end, so
     * BAT_CYCLES spans every task AND the host requeue gaps between them —
     * which is what makes it comparable to the wall frame rather than to
     * fpga_cycles. Per-port ar_valid/ar_stall/ar_fire is the ONLY instrument
     * that can say whether port 0 fired; TGEN_DBG_AXI_CHAN is a live port-1
     * poll and cannot answer it even in principle.
     *
     * bstat_ok is 0 when the shutter failed, and also when something outside
     * this call disarmed the counters mid-stream — a CLST global reset
     * (bw_trace_start) does exactly that. Read the identity check before the
     * numbers: a row that fails it is not a measurement. */
    tgen_bstat_t bstat;
    int          bstat_ok;

    /* ---- partial-write witness, read after the last task drained ---------
     * @pw_witness[p] is the strobe on that port's last non-barrier W beat, off
     * the WIRE. @pw_pbeats[p] is how many W beats on that port carried a
     * strobe that was not all-ones, DIFFERENCED across this stream.
     *
     * A partial row is only a partial row if pbeats equals the write ops the
     * port completed. "The last beat was masked" is not the same claim, and it
     * is the one a witness register alone can make. @pw_ok is 0 when the
     * readback failed or the image has no witness. */
    uint64_t     pw_witness[2];
    uint64_t     pw_pbeats[2];
    int          pw_ok;
} bw_dev_res_t;

typedef struct {
    uint8_t    hint4;         /* TGEN_HINT_RD_* / TGEN_HINT_WR_*           */
    int        is_write;
    int        loops;         /* passes over the walked window             */
    /* Aggregate offered-load cap in Mops/s across ALL ports; 0 = unpaced.
     *
     * The RTL's TGEN_RATE_REG is PER ENGINE and each engine drives one AXI
     * port, so bw_tgen splits this total by @ports before programming it
     * (traffic_generator.h: "an aggregate above 400 must be split across the
     * two ports").  The cap is an UPPER BOUND, never a measurement: read the
     * achieved rate back from the batch stats, and a row whose achieved rate
     * sits well below its cap is itself the finding -- that is where the path,
     * not the generator, became the limit. */
    double     rate_mops;
    int        ports;         /* 1 = port 1 alone (the historical legacy
                               * launch), 2 = both AXI ports. 0 reads as 1,
                               * so a caller that predates the field keeps
                               * exactly the behaviour it had.
                               *
                               * WHAT 2 CHANGES AND WHAT IT DOES NOT. Each
                               * task is split even/odd across the engines
                               * (port 1 gets the even lines, port 0 the odd,
                               * both at stride 128), so the UNION of the two
                               * streams is the identical set of lines in the
                               * identical order that ports=1 would have
                               * walked. Working set, hint, target and
                               * allocation are unchanged; only the number of
                               * request ports offering them differs. That is
                               * what makes a 1-vs-2 pair a controlled
                               * comparison rather than two experiments.
                               *
                               * One port alone already saturates a
                               * 1-request-per-PLD-cycle AXI interface at
                               * ~398 Mops/s, so every device bandwidth
                               * plateau this project measured before the
                               * second port is a GENERATOR ceiling. ports=2
                               * raises that ceiling to ~800 Mops/s; it does
                               * not remove it.                             */
    /* ---- port 0's own direction: the one-read-one-write row ------------
     *
     * 0 (what a memset or an unmentioned designated initialiser gives, i.e.
     * every historical caller) = port 0 inherits @is_write / @hint4 and each
     * task is split EVEN/ODD across the two engines.
     *
     * 1 = port 0 runs @p0_is_write with @p0_hint4, and each task is split
     * into two CONTIGUOUS halves instead: port 1 walks the lower half, port 0
     * the upper. The halves are what make the row legal — a read engine and a
     * write engine interleaved over the same lines would be measuring
     * coherence order, not bandwidth. Disjoint ranges mean neither port's
     * result depends on the other's timing.
     *
     * THE POLARITY IS DELIBERATE. "Inherit" has to be the zero value, because
     * this field is reached by memset in half a dozen call sites that predate
     * it; an encoding where 0 meant "port 0 reads" would silently turn every
     * existing write row into a half-write row.
     *
     * READ THE PER-PORT RATES WITH THE STALL FRACTION. The batch retires only
     * when BOTH engines finish their half, so the faster port idles at the end
     * of every task: its FIRE count is unchanged, its STALL count stays 0, and
     * its rate over BAT_CYCLES falls. A per-port rate below solo with
     * stall_frac ~ 0 is that idle, not backpressure.
     *
     * Requires ports == 2. bw_dev_stream refuses it on one port rather than
     * silently running port 1's direction alone. */
    int        p0_own_dir;
    int        p0_is_write;   /* port 0's direction; read only when
                               * p0_own_dir                                */
    uint8_t    p0_hint4;      /* port 0's TGEN_HINT_*; read only when
                               * p0_own_dir                                */

    bw_chain_t chain;
    uint32_t   mode;          /* TGEN_MODE_* bits; 0 = open loop           */
    uint32_t   max_outstanding; /* GLOBAL AXI outstanding cap shared by both
                               * engines (device_admission ds 2026-09-08 §2).
                               * 0 = the limiter is bypassed and the stream
                               * is the historical open loop. NOT per port:
                               * with 1 and two active ports there is ONE
                               * request in flight and the arbiter
                               * alternates. Non-zero needs a bitstream with
                               * TGEN_WINDOW_CAP; bw_dev_stream refuses it
                               * otherwise rather than let a dropped MMIO
                               * write turn the cell into an unbounded one. */
    uint32_t   max_times;     /* split a chunk if it exceeds this many ops;
                               * 0 = no split. Guards the 32-bit cycle
                               * counter (~8.5 s at 400 MHz) and bounds the
                               * requeue granularity.                       */
    uint64_t   window_bytes;  /* walk only the first N bytes of the buffer
                               * on every pass; 0 = the whole buffer.
                               *
                               * This separates the ALLOCATION size (which
                               * must be MiB-scale and hugetlb-backed to be
                               * PA-contiguous, or the stream degenerates
                               * into many tiny host-requeued tasks) from the
                               * WORKING SET the device actually revisits.
                               * A window at or below the DCOH capacity plus
                               * loops > 1 is the device-cache-hit case:
                               * pass 1 fills, passes 2..N hit.             */
    int        target_hdm;    /* TGEN_CACHE_HINT[6] -> a{r,w}user[5]. MUST
                               * match where the buffer physically is; see
                               * the SAFETY note above.                     */
    /* ---- partial write: the AXI byte strobe (ds 2026-09-10) ------------
     *
     * 0 = FULL LINE, which is what every caller written before this gets and
     * what makes those rows byte-for-byte the historical ones.
     *
     * A non-zero strobe changes the D2H OPCODE, not the payload size: the
     * `nc` hint emits WOWrInv instead of WOWrInvF and `nc_push` emits WrInv
     * instead of ItoMWr. Two consequences for a bandwidth row:
     *
     *   - The row is a different protocol flow, not the same one with fewer
     *     bytes. WrInv in particular does not have ItoMWr's host-cache push
     *     semantics, so a partial `nc_push` row and a full one are not two
     *     points on a payload axis.
     *   - GiB/s is ambiguous and must be reported twice. `write_bytes`
     *     (popcount) is what the write actually updates; 64 is what a
     *     line-equivalent figure charges. bw_run emits both and names them
     *     apart. Do not put a partial row on a full-line GiB/s axis without
     *     saying which one it is.
     *
     * Needs a bitstream with TGEN_PW_ID. bw_dev_stream REFUSES a non-zero
     * strobe otherwise rather than let a dropped MMIO write turn the cell into
     * a full-line one under the partial row's name — the same rule as
     * max_outstanding. A read stream refuses it too: a read has no W beat.
     *
     * @p0_wstrb is port 0's, read only when @p0_own_dir; otherwise port 0
     * inherits @wstrb along with the direction and hint. */
    uint64_t   wstrb;
    uint64_t   p0_wstrb;
    int        d2h_bypass;    /* TGEN_CACHE_HINT[7] -> a{r,w}user[4]: device
                               * bias, the device resolves coherence locally
                               * instead of asking the host. Legal only with
                               * target_hdm=1 (bw_dev_stream refuses the pair
                               * 1/0 rather than issuing a meaningless
                               * request), and it obliges the caller to run a
                               * post-run tgen_ext_flush_dev(). See the SAFETY
                               * note above. 0 = host bias, which is what
                               * every caller that omits the field gets.    */
} bw_dev_cfg_t;

/**
 * bw_dev_stream - run (loops x buffer) of single-beat 64 B device requests.
 *
 * One TGEN task per contiguous chunk (per loop), so a fragmented buffer costs
 * more requeues but still streams correctly. target_hdm is hard-wired to 0.
 *
 * Returns 0 on success, -1 on error with details in @out->err.
 */
int bw_dev_stream(tgen_handle_t *h, const bw_buf_t *buf,
                  const bw_dev_cfg_t *cfg, bw_dev_res_t *out);

/* Lines ONE pass walks = window_bytes clamped to the buffer (0 = whole
 * buffer). This — not buf->bytes — is the working set to report. */
uint64_t bw_dev_pass_lines(const bw_buf_t *buf, uint64_t window_bytes);

/* TIMES of the largest task the stream will issue. The per-task size sets the
 * requeue granularity, so this is what a low duty has to be read against.
 * Derived from the real task generator, so it cannot drift from it. */
uint64_t bw_dev_max_task(const bw_buf_t *buf, const bw_dev_cfg_t *cfg);

/* ---- TGEN self-report trace window ------------------------------------- */
/* The trace ring holds 1024 beats (= 512 ops) and the host pop path is ~4
 * MMIO ops per beat, far slower than line rate, so this is a SAMPLED window
 * over the start of the run, not full coverage. Drops are silent. */

typedef struct bw_trace bw_trace_t;

/* Start a background drain thread capturing up to @max_beats beats.
 * Requires the shared CLST timeline to be running (the ring only pushes while
 * global_running is set) — bw_trace_start does the global reset+start itself.
 * Returns NULL on failure. */
bw_trace_t *bw_trace_start(tgen_handle_t *h, size_t max_beats);

/* Stop the drain thread and compute percentiles over paired ops.
 * @out_p50/p95/p99 are in nanoseconds; @out_pairs gets the pair count.
 * Returns 0 on success. */
int bw_trace_stop(bw_trace_t *t, double *out_p50, double *out_p95,
                  double *out_p99, size_t *out_pairs);

/* ---- AXI valid/ready duty sampler --------------------------------------- */
/* Samples TGEN_DBG_AXI_CHAN (live, 2FF-synced, per-bit skew -> statistics
 * only). Discriminates the test plan's row-1 bottleneck: valid asserted while
 * ready is low means the CXL IP / DCOH is backpressuring the generator. */

typedef struct bw_axi bw_axi_t;

typedef struct {
    double ar_valid;   /* fraction of samples with arvalid  */
    double ar_stall;   /* fraction with arvalid && !arready  */
    double aw_valid;
    double aw_stall;
    double w_stall;
    double r_valid;
    uint64_t nsamples;
} bw_axi_res_t;

bw_axi_t *bw_axi_start(tgen_handle_t *h, unsigned period_us);
int       bw_axi_stop (bw_axi_t *a, bw_axi_res_t *out);

#endif /* __BW_TGEN_H__ */
