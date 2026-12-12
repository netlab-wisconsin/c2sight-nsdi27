/**
 * File: src/bandwidth/bw_tgen.c
 * Author: Peichen Guo (harness scaffolded with Claude)
 * Email: pguo36@wisc.edu
 * Description:
 *   Device-initiated (CXL.cache D2H) stream engine for the bandwidth harness.
 *   Implements include/bandwidth/bw_tgen.h against the RTL contract in
 *   .../traffic_monitor/traffic_generator_csr.sv and traffic_generator_axi.sv.
 *
 *   Three instruments live here, and two of them are host-MMIO hungry:
 *
 *     bw_dev_stream()          the measurement itself — one TGEN task per
 *                              physically-contiguous chunk per loop.
 *     bw_trace_start/stop()    drains the TGEN self-report ring (2 beats per
 *                              device op) for a per-op latency distribution.
 *     bw_axi_start/stop()      samples the AXI valid/ready snapshot to see
 *                              whether the CXL IP is backpressuring us.
 *
 *   The trace drain and the AXI sampler BOTH poll BAR2 from a background
 *   thread, and every BAR read is a ~1 us non-posted PCIe round trip that
 *   contends with the main thread's own polling. Running both at once makes
 *   each one sample slower and skews the other's statistics, so exactly one
 *   should be active per run. The caller enforces that; this file does not.
 *
 *   SAFETY — target_hdm is forwarded from cfg->target_hdm, verbatim and
 *   unchecked. Driving a{r,w}user[5] wrong wedges the DCOH MSHR and only a
 *   power cycle recovers it (doc/hdm_wedge_issue.md). This file cannot check
 *   the bit: it holds the buffer's PAs but not the device's HDM window. The
 *   CALLER owns that invariant — bw_run derives the bit from
 *   bw_buf_pa_within_node() against the discovered HDM node and refuses any
 *   buffer it cannot prove is wholly on one side of the boundary.
 *
 *   SAFETY — d2h_bypass (device bias) rides that same proof. The two checks
 *   this file CAN make it does make, because both are decidable from the cfg
 *   alone: device bias without target_hdm is meaningless, and device bias
 *   under TGEN_MODE_PRESSURE is refused by the RTL. What it cannot do is
 *   discharge the post-run tgen_ext_flush_dev() duty — the residue outlives
 *   this call, so the flush belongs to whoever owns the cell (bw_run's out:
 *   unwind). See the SAFETY note in include/bandwidth/bw_tgen.h.
 *
 *   Chaining, and why BW_CHAIN_QUEUED exists: the CSR side snapshots the LIVE
 *   cfg registers into a command packet at push time and auto-clears
 *   DATA_FRAME_VALID on that same cycle (traffic_generator_csr.sv:
 *   "if (data_frame_valid && cmd_wrreq) data_frame_valid <= 1'b0"). The packet
 *   then sits in a 4-deep CSR->AXI FIFO, so the AXI engine can pick up the
 *   next task on the cycle it finishes the current one. Programming task k+1
 *   while task k is still running therefore removes the host requeue gap from
 *   the middle of the stream. The rule that makes it safe is exactly the
 *   auto-clear: never touch TIMES/ADDRESS until DATA_FRAME_VALID reads 0.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* the Makefile already passes -D_GNU_SOURCE */
#endif

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "avmm.h"
#include "clst_monitor_host.h"
#include "traffic_generator.h"
#include "bandwidth/bw_alloc.h"
#include "bandwidth/bw_stats.h"
#include "bandwidth/bw_tgen.h"

/* Every poll loop is bounded. An unattended sweep must fail a cell loudly
 * rather than hang forever on a wedged IP. 5 s is also the right order for
 * the task-size guard: the FPGA's 32-bit cycle counter saturates at ~10.7 s
 * @400 MHz, so any single task that would outlive this timeout is already
 * too big to time. */
#define BW_POLL_TIMEOUT_NS   5000000000ull
#define BW_RECOVER_TIMEOUT_NS 1000000000ull

/* Write pattern. The delta makes every line in a task carry different data,
 * so nothing in the path (IP, DCOH, memory side) can flatter write bandwidth
 * by collapsing a repeated payload, and a data check stays possible later. */
#define BW_WR_PATTERN        0xA5A5A5A5A5A5A5A5ull
#define BW_WR_PATTERN_DELTA  0x40ull

#define BW_LINE_BYTES        64u

/* TGEN_DBG_AXI_CHAN bit positions (traffic_generator.h). */
#define BW_AXI_AWREADY  (1ull << 0)
#define BW_AXI_AWVALID  (1ull << 1)
#define BW_AXI_WREADY   (1ull << 2)
#define BW_AXI_WVALID   (1ull << 3)
#define BW_AXI_ARREADY  (1ull << 32)
#define BW_AXI_ARVALID  (1ull << 33)
#define BW_AXI_RVALID   (1ull << 35)

/* ---- small helpers ------------------------------------------------------ */

static inline int bw_rd64(tgen_handle_t *h, uint32_t off, uint64_t *v)
{
    return avmm_mem_read64(&h->mem, (off_t)off, v);
}

static inline int bw_wr64(tgen_handle_t *h, uint32_t off, uint64_t v)
{
    return avmm_mem_write64(&h->mem, (off_t)off, v);
}

static uint64_t bw_mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/*
 * Poll @off until (value & @mask) is nonzero (@want_set) or zero (!@want_set).
 * Returns 0 on match, -110 on timeout, -1 on MMIO error. @out_val, if given,
 * receives the last value read (useful on the timeout path).
 */
static int bw_poll(tgen_handle_t *h, uint32_t off, uint64_t mask,
                   int want_set, uint64_t *out_val, uint64_t timeout_ns)
{
    uint64_t deadline = bw_mono_ns() + timeout_ns;

    for (;;) {
        uint64_t v = 0;
        if (bw_rd64(h, off, &v) != 0)
            return -1;
        if (out_val)
            *out_val = v;
        if (((v & mask) != 0) == (want_set != 0))
            return 0;
        if (bw_mono_ns() >= deadline)
            return -110;
    }
}

/* Close the batch-stats shutter into @out. Separate from the arm so the two
 * error paths that need it (recovery, and the normal end of the stream) share
 * one implementation. A shutter failure is not a stream failure: it means the
 * AXI clock domain is not advancing, which the batch's own completion will
 * already have reported. */
static int bw_dev_shutter(tgen_handle_t *h, bw_dev_res_t *out)
{
    if (!out) return 0;
    if (tgen_bstat_snapshot(h, &out->bstat, /*timeout_ms=*/10u) != 0) {
        out->bstat_ok = 0;
        return -1;
    }
    out->bstat_ok = 1;
    return 0;
}

/*
 * Bring the engine back to a launchable state after an error or a timeout.
 *
 * TASK_DONE_ACK comes first: a completion left sitting in the CSR shadow keeps
 * DEVICE_READY at 0 forever (device_ready is gated on !rsp_valid).
 *
 * In BW_CHAIN_QUEUED a later task may already be sitting in the 4-deep cmd
 * FIFO ahead of our soft-reset command, so that task still executes and lands
 * one more completion in the shadow *after* the reset. The second ACK+reset
 * pair mops that up. If it lands even later, the next bw_dev_stream()'s
 * tgen_reset() clears it at push time (traffic_generator_csr.sv clears the
 * shadow on "cmd_wrreq && soft_reset").
 */
static void bw_dev_recover(tgen_handle_t *h, bw_dev_res_t *out)
{
    /* SHUTTER FIRST, AND THIS IS WHY IT LIVES HERE. Every error path in
     * bw_dev_stream() ends in this function, and this function's second act is
     * a soft reset — which traffic_generator_axi.sv folds into
     * bstat_disarm_strobe, zeroing all 45 counters. A snapshot taken after the
     * recovery would be all zeros and would read as "neither port ever fired",
     * which is the opposite of the truth on exactly the question BSTAT exists
     * to answer. A failed batch's per-port ar_valid/ar_stall/ar_fire is the
     * most useful thing in the log — it separates "port 0 was never
     * configured" from "port 0 offered and the fabric refused it" — so it is
     * taken before anything is disturbed, and its own failure is not allowed
     * to derail the recovery. */
    if (out && bw_dev_shutter(h, out) != 0)
        out->bstat_ok = 0;

    (void)bw_wr64(h, TGEN_TASK_DONE_ACK, 1ull);
    (void)tgen_reset(h);
    if (bw_poll(h, TGEN_DEVICE_READY, 1ull, 1, NULL,
                BW_RECOVER_TIMEOUT_NS) != 0) {
        (void)bw_wr64(h, TGEN_TASK_DONE_ACK, 1ull);
        (void)tgen_reset(h);
    }
}

/* ---- task generator ------------------------------------------------------
 *
 * The device walks a LINEAR physical range, so one task can only cover one
 * physically-contiguous chunk. On top of that we optionally split a chunk into
 * max_times-sized tasks: that keeps each task's 32-bit PLD cycle count away
 * from saturation and bounds how much work a single requeue commits to.
 * Generated lazily so a max_times=1 run over a 1 GiB buffer costs no memory.
 */

typedef struct {
    uint64_t addr;   /* physical byte address of the first line */
    uint32_t times;  /* lines in this task                      */
} bw_task_t;

typedef struct {
    const bw_buf_t *buf;
    uint32_t        max_times;
    uint64_t        window_lines; /* per-pass cap; 0 = whole buffer      */
    int             loops;
    int             loop;
    int             chunk;
    uint64_t        line_off;  /* lines already emitted from this chunk */
    uint64_t        pass_lines;/* lines already emitted in this pass    */
} bw_taskgen_t;

static void bw_taskgen_init(bw_taskgen_t *g, const bw_buf_t *buf,
                            int loops, uint32_t max_times,
                            uint64_t window_lines)
{
    g->buf          = buf;
    g->max_times    = max_times;
    g->window_lines = window_lines;
    g->loops        = loops;
    g->loop         = 0;
    g->chunk        = 0;
    g->line_off     = 0;
    g->pass_lines   = 0;
}

static int bw_taskgen_next(bw_taskgen_t *g, bw_task_t *out);

uint64_t bw_dev_pass_lines(const bw_buf_t *buf, uint64_t window_bytes)
{
    uint64_t window_lines = window_bytes / BW_LINE_BYTES;
    uint64_t total = 0;

    if (!buf) return 0;
    for (int i = 0; i < buf->nchunks; i++)
        total += buf->chunks[i].bytes / BW_LINE_BYTES;
    if (window_lines && window_lines < total)
        return window_lines;
    return total;
}

uint64_t bw_dev_max_task(const bw_buf_t *buf, const bw_dev_cfg_t *cfg)
{
    bw_taskgen_t g;
    bw_task_t t;
    uint64_t best = 0;

    if (!buf || !cfg) return 0;
    /* One pass is enough: every pass emits the identical task list. */
    bw_taskgen_init(&g, buf, 1, cfg->max_times,
                    cfg->window_bytes / BW_LINE_BYTES);
    while (bw_taskgen_next(&g, &t))
        if (t.times > best) best = t.times;
    return best;
}

/* Returns 1 and fills @out, or 0 when the work list is exhausted. */
static int bw_taskgen_next(bw_taskgen_t *g, bw_task_t *out)
{
    for (;;) {
        int pass_done;

        if (g->loop >= g->loops)
            return 0;

        /* End of a pass, by window exhaustion or by running out of buffer.
         * Both restart at chunk 0, which is what makes passes 2..N revisit
         * the same lines and therefore hit the device cache. */
        pass_done = (g->chunk >= g->buf->nchunks) ||
                    (g->window_lines && g->pass_lines >= g->window_lines);
        if (pass_done) {
            g->loop++;
            g->chunk      = 0;
            g->line_off   = 0;
            g->pass_lines = 0;
            continue;
        }

        const bw_chunk_t *c = &g->buf->chunks[g->chunk];
        uint64_t lines = c->bytes / BW_LINE_BYTES;
        if (g->line_off >= lines) {
            g->chunk++;
            g->line_off = 0;
            continue;
        }

        uint64_t n = lines - g->line_off;
        if (g->max_times && n > (uint64_t)g->max_times)
            n = g->max_times;
        if (g->window_lines) {
            uint64_t rem = g->window_lines - g->pass_lines;
            if (n > rem)
                n = rem;
        }
        if (n > 0xFFFFFFFFull)          /* TIMES is a 32-bit register */
            n = 0xFFFFFFFFull;

        out->addr  = c->phys + g->line_off * BW_LINE_BYTES;
        out->times = (uint32_t)n;
        g->line_off   += n;
        g->pass_lines += n;
        return 1;
    }
}

/* ---- (A) the stream ------------------------------------------------------ */

/* Program the per-task registers and hand the task to the engine. The sticky
 * cfg regs (hint / pattern / delta / stride) are written once by the caller. */
static int bw_launch(tgen_handle_t *h, const bw_task_t *t)
{
    if (bw_wr64(h, TGEN_TIMES_REG, (uint64_t)t->times) != 0)
        return -1;
    if (bw_wr64(h, TGEN_ADDRESS_REG, t->addr) != 0)
        return -1;
    if (bw_wr64(h, TGEN_DATA_FRAME_VALID, 1ull) != 0)
        return -1;
    return 0;
}

/* ---- the two-port launch ------------------------------------------------ */
/*
 * The dual path costs more host MMIO per task than the legacy one: the whole
 * config bank is re-written per LEG (the CSR holds one bank and the CONFIG_Pn
 * command snapshots it), so a task is 8 writes + 1 command, twice, plus the
 * START — against the legacy path's 3 writes. Two cmd_pending polls sit
 * between them, and those are reads, i.e. ~1 us round trips each.
 *
 * That gap is why max_times matters more here. At the two-port ceiling a
 * 262144-op task runs ~330 us and the ~3 us of programming is under 1 %; a
 * 32768-op task (one un-coalesced 2 MiB hugepage) runs ~41 us and the same
 * gap is ~7 %. The duty column reports it either way — read it before
 * reading the rate, exactly as on the single-port rows.
 */
static int bw_launch_dual(tgen_handle_t *h, const bw_task_t *t,
                          const tgen_config_t *proto,
                          const tgen_config_t *proto0)
{
    tgen_config_t c1, c0;

    if (proto0) {
        /* PORT 0 HAS ITS OWN DIRECTION. Contiguous halves, not even/odd: the
         * two engines must never meet on a line, or a read row and a write row
         * become one coherence experiment wearing a bandwidth row's name. The
         * stride stays at one line — see tgen_dual_halves_cfg. */
        tgen_dual_halves_cfg(proto, proto0, t->addr, t->times, BW_LINE_BYTES,
                             &c1, &c0);
    } else {
        /* stride is the SINGLE-port stride here; tgen_dual_split_cfg doubles it
         * for both legs and offsets port 0 by one line, so the union of the two
         * walks is bit-for-bit the walk ports=1 would have made. */
        tgen_dual_split_cfg(proto, t->addr, t->times, BW_LINE_BYTES, &c1, &c0);
    }
    return tgen_dual_launch(h, &c1, c0.times ? &c0 : NULL, /*timeout_ms=*/0);
}

/* One task onto the engines, by port count. The single-port arm keeps the
 * historical LAUNCH_LEGACY path byte for byte, so a ports=1 row of a dual-port
 * sweep is the SAME measurement the repo's existing rows are — that is what
 * lets the 398 Mops/s anchor be used to validate the ruler. */
static int bw_launch_task(tgen_handle_t *h, const bw_task_t *t, int dual,
                          const tgen_config_t *proto,
                          const tgen_config_t *proto0)
{
    return dual ? bw_launch_dual(h, t, proto, proto0) : bw_launch(h, t);
}

/* Fold one completed task's LAST_TASK_DONE word into the result.
 *
 * @h/@dual: on a two-port task the completion word carries port 1's cycle
 * count only; port 0's rides TGEN_P0_STATUS, which is part of the SAME
 * response shadow (traffic_generator_csr.sv:515) and so still belongs to this
 * task until it is ACKed. The engine-busy span of the task is the MAX of the
 * two, never the sum: the engines run concurrently, and adding them would
 * double-count wall time and halve every reported rate. */
static void bw_accumulate(tgen_handle_t *h, int dual, bw_dev_res_t *out,
                          uint64_t done, uint32_t times)
{
    uint64_t span = (done >> 32);

    if (dual) {
        uint64_t p0 = 0;
        if (bw_rd64(h, TGEN_P0_STATUS, &p0) == 0) {
            if ((p0 >> 32) > span) span = (p0 >> 32);
            if (p0 & (1ull << 3)) out->cycles_ovfl = 1;
        }
    }

    out->fpga_cycles   += span;
    out->completed_ops += times;
    out->ntasks++;
    if (done & (1ull << 3))
        out->cycles_ovfl = 1;
}

/* Record what the engine got through before it failed, from the completion
 * shadow: DBG_COUNTERS = {resp_counter[63:32], req_counter[31:0]}. */
static void bw_record_partial(tgen_handle_t *h, bw_dev_res_t *out)
{
    uint64_t dbg = 0;

    if (bw_rd64(h, TGEN_DBG_COUNTERS, &dbg) != 0)
        return;
    out->issued_ops     = out->completed_ops + (uint32_t)(dbg & 0xFFFFFFFFull);
    out->completed_ops += (uint32_t)(dbg >> 32);
}

int bw_dev_stream(tgen_handle_t *h, const bw_buf_t *buf,
                  const bw_dev_cfg_t *cfg, bw_dev_res_t *out)
{
    bw_taskgen_t g;
    bw_task_t cur, nxt;
    tgen_config_t proto, proto0;
    const tgen_config_t *p0proto = NULL;
    uint64_t hint;
    uint64_t t_start, t_end;
    int dual;
    int have_next;
    int rc;

    if (!h || !buf || !cfg || !out)
        return -1;

    memset(out, 0, sizeof(*out));
    dual = (cfg->ports >= 2);

    if (buf->nchunks <= 0 || !buf->chunks || cfg->loops <= 0) {
        out->err = -1;
        return -1;
    }

    /* Two refusals this file can decide from the cfg alone. Both fire BEFORE
     * any register write, so a refused stream leaves the device exactly as it
     * was found and needs no recovery.
     *
     * 1. Bit 7 without bit 6. a{r,w}user[4] only has a meaning for a PA inside
     *    the device's HDM range, and the RTL does not check that — so a
     *    host-attached device-bias request is not an error the hardware will
     *    report, it is a row that silently means nothing. Refusing the pair
     *    here also protects the callers that build a bw_dev_cfg_t themselves
     *    (bw_setup_state's dcoh_warm pass), not just bw_run's CLI gate.
     *
     * 2. TGEN_MODE_PRESSURE, at all. This is where the plan's "refuse device
     *    bias together with any pressure helper" lands, and it is refused a
     *    fortiori: under MODE[3] the RTL reinterprets TIMES as the active-set
     *    SIZE and takes the op count from TGEN_PRESSURE_OPS, so every
     *    assumption below — one task per chunk, completed_ops == sum(TIMES),
     *    a completion to wait on — is void. With PRESSURE_OPS at 0 the task
     *    never completes at all and the stream would sit in bw_poll until the
     *    5 s timeout, then "recover" a device that was working correctly. And
     *    the pressure guard table refuses d2h_bypass and target_hdm anyway
     *    (fpga_spec §4.12), which is every HDM row here. Pressure has its own
     *    L1 API — tgen_pressure_start/stop — and that is where it belongs. */
    if (cfg->d2h_bypass && !cfg->target_hdm) {
        fprintf(stderr, "bw_dev_stream: REFUSED d2h_bypass=1 with target_hdm=0 "
                        "— device bias is meaningful only for an HDM PA.\n");
        out->err = -1;
        return -1;
    }
    if (cfg->mode & TGEN_MODE_PRESSURE) {
        fprintf(stderr, "bw_dev_stream: REFUSED TGEN_MODE_PRESSURE — this "
                        "engine counts ops per task, which active-set pressure "
                        "redefines%s. Use tgen_pressure_start/stop.\n",
                cfg->d2h_bypass ? " (and the RTL refuses d2h_bypass under it)"
                                : "");
        out->err = -1;
        return -1;
    }
    /* 3b. Port 0's own direction is a property of the SECOND ENGINE. On one
     *     port there is no second engine, so the flag would silently run
     *     port 1's direction alone and publish a mixed row's name over an
     *     unmixed measurement. */
    if (cfg->p0_own_dir && !dual) {
        fprintf(stderr, "bw_dev_stream: REFUSED p0_own_dir with ports=1 — "
                        "port 0's direction needs port 0.\n");
        out->err = -1;
        return -1;
    }
    /* 3c. A byte strobe on a READ stream. Reads have no W beat, so the mask
     *     could not reach the wire; accepting it would file a full read under
     *     a partial-write row name. Checked per port, because p0_own_dir can
     *     make one leg a read. */
    if ((cfg->wstrb && !cfg->is_write) ||
        (cfg->p0_own_dir && cfg->p0_wstrb && !cfg->p0_is_write)) {
        fprintf(stderr, "bw_dev_stream: REFUSED a byte strobe on a READ leg — "
                        "a read issues no W beat, so the mask cannot reach the "
                        "wire and the row would be a full read wearing a "
                        "partial-write name.\n");
        out->err = -1;
        return -1;
    }
    /* 3d. A partial strobe on an image that has no strobe bank. The probe is a
     *     BAR READ, so it belongs here with the other pre-write refusals: a
     *     refused stream then leaves the device exactly as it was found. It is
     *     a refusal and not a warning because a dropped mask write produces a
     *     perfectly ordinary FULL-LINE WOWrInvF/ItoMWr, which would be filed
     *     under the partial row's name with nothing disagreeing. */
    if (((cfg->wstrb && tgen_wstrb_resolve(cfg->wstrb) != TGEN_WSTRB_FULL) ||
         (dual && cfg->p0_own_dir && cfg->p0_wstrb &&
          tgen_wstrb_resolve(cfg->p0_wstrb) != TGEN_WSTRB_FULL)) &&
        tgen_pw_probe(h, NULL) != 0) {
        out->err = -1;
        return -1;               /* tgen_pw_probe printed the reason */
    }
    /* 3. A two-port stream needs at least two lines per task to split. One
     *    line would arm port 1 alone and quietly measure the single-port
     *    corner under the dual-port row's name. */
    if (dual && bw_dev_pass_lines(buf, cfg->window_bytes) < 2) {
        fprintf(stderr, "bw_dev_stream: REFUSED ports=2 with a %llu-line pass "
                        "— the even/odd split needs at least 2 lines, and a "
                        "1-line dual row is really a single-port row.\n",
                (unsigned long long)bw_dev_pass_lines(buf, cfg->window_bytes));
        out->err = -1;
        return -1;
    }

    if (tgen_reset(h) != 0 || tgen_set_mode(h, cfg->mode) != 0) {
        out->err = -1;
        return -1;
    }

    /* 4. The global AXI window, AFTER the reset that drained the generator and
     *    BEFORE the first task. tgen_window_set() refuses a non-zero N on a
     *    bitstream with no limiter and on a generator that is not drained;
     *    both are hard errors here rather than warnings, because a dropped
     *    cap produces a perfectly ordinary unbounded stream that would be
     *    filed under the capped cell's name. N = 0 is a no-op write and is
     *    accepted on every image, which is what keeps every pre-limiter
     *    caller (all of them, at the time of writing) unchanged. */
    if (tgen_window_set(h, cfg->max_outstanding) != 0) {
        out->err = -1;
        return -1;
    }

    /* ARM POINT, and it can only be here. tgen_reset() above raises
     * global_reset_strobe, which traffic_generator_axi.sv folds into
     * bstat_disarm_strobe: it zeroes the 45 counters and clears `armed`. So an
     * arm placed before the reset reads back all zeros. Placed here it spans
     * every task of the stream plus the host requeue gaps between them, which
     * is what makes BAT_CYCLES comparable to the WALL frame rather than to
     * fpga_cycles.
     *
     * Armed for the SINGLE-port path too. The per-port stall fractions are the
     * only way to tell a device-limited row from a host-uncore-limited one
     * (an idle uncore backpressures the AR channel and looks exactly like a
     * shared issue slot — dualport_issue_rate.md §4), and that trap is not
     * specific to two ports. A failed arm is not fatal: the stream is still a
     * valid rate measurement, it just loses its in-fabric witness. */
    if (tgen_bstat_arm(h) != 0)
        fprintf(stderr, "[bw_tgen] warn: BSTAT arm failed — this row will have "
                        "no per-port ar_valid/ar_stall/ar_fire witness\n");

    /* Sticky config, written once for the whole stream. Bits 6 (target_hdm)
     * and 7 (d2h_bypass) come from the caller, which is required to have
     * PROVEN the buffer's location first — see the SAFETY notes at the top of
     * the file.
     *
     * The packing goes through the L1 packer rather than being open-coded
     * here. This file used to carry a THIRD copy of that expression beside
     * tgen_run_timed()'s and tgen_write_cfg_regs()', all three masking the
     * caller's hint with 0xF — which is exactly how bit 7 came to have no path
     * to the register when the RTL grew d2h_bypass. A copy in a different
     * layer is the worst of the three, because the L1 unit test cannot see it.
     * Only the fields a bandwidth stream can vary are set; everything else
     * (follow-up read, patterns, pressure limit) stays at its zero default. */
    {
        tgen_config_t hcfg;
        memset(&hcfg, 0, sizeof(hcfg));
        hcfg.cache_hint = cfg->hint4;
        hcfg.is_write   = cfg->is_write;
        hcfg.target_hdm = cfg->target_hdm;
        hcfg.d2h_bypass = cfg->d2h_bypass;
        hint = tgen_pack_hint_reg(&hcfg);
    }

    /* TGEN_RATE and TGEN_PRESSURE_OPS are written on every stream for the same
     * reason tgen_run_timed() writes them on every task: both are sticky config
     * registers that no reset clears, so a cap or a limit left behind by
     * somebody else's pressure run must not be able to leak into this one.
     * PRESSURE_OPS is inert while MODE[3] is clear — and tgen_set_mode(cfg->mode)
     * above pins the whole mode word, so a stale MODE[3] cannot survive into
     * this stream either.
     *
     * TGEN_RATE has NO such qualifier: traffic_generator_engine.sv computes
     * `pace_off = (cfg_rate_inc == '0)` unconditionally, so a leftover cap
     * throttles this stream with no error and no witness — the completion is
     * clean, the iMC miss witness still reads ~1.00/op, and the only symptom is
     * a GiB/s number that is quietly too low. So the value is written on EVERY
     * launch, whether or not this run paces: cfg->rate_mops == 0 programs 0 and
     * is bit-for-bit the unpaced engine.
     *
     * The register is PER ENGINE and each engine drives one AXI port, so an
     * aggregate cap is split by the port count here rather than by the caller
     * (traffic_generator.h). */
    const int  n_ports  = (cfg->ports == 2) ? 2 : 1;
    const double per_eng = (cfg->rate_mops > 0.0)
                         ? cfg->rate_mops / (double)n_ports : 0.0;

    /* THE BYTE STROBE, and it has to be here rather than left to the L1 launch
     * path. The single-port arm is bw_launch(), which writes ADDRESS/TIMES and
     * DATA_FRAME_VALID directly and never goes through tgen_write_cfg_regs()
     * — so tgen_pw_arm() would never run on a ports=1 stream. Writing it into
     * the sticky block covers both arms: the register is per port and survives
     * every task of the stream, exactly like TGEN_CACHE_HINT above.
     *
     * BOTH BANKS ARE WRITTEN ON EVERY STREAM, port 0 included even when it is
     * idle. That is the sticky rule: a mask another process left in bank 0
     * would turn the next two-port full-line row into a half-partial one, and
     * nothing in the completion path would disagree. */
    {
        uint64_t w1 = tgen_wstrb_resolve(cfg->wstrb);
        uint64_t w0 = cfg->p0_own_dir ? tgen_wstrb_resolve(cfg->p0_wstrb) : w1;
        uint64_t rb;
        int partial = (w1 != TGEN_WSTRB_FULL) ||
                      (dual && w0 != TGEN_WSTRB_FULL);

        if (!dual) w0 = TGEN_WSTRB_FULL;      /* idle port: leave it disarmed */

        /* The capability was already checked, before any register write —
         * see refusal 3d. What is left here is the write and its readback. */
        if (bw_wr64(h, TGEN_PW_WSTRB_REG(1), w1) != 0 ||
            bw_wr64(h, TGEN_PW_WSTRB_REG(0), w0) != 0) {
            out->err = -1;
            return -1;
        }
        if (partial &&
            (bw_rd64(h, TGEN_PW_WSTRB_REG(1), &rb) != 0 || rb != w1 ||
             bw_rd64(h, TGEN_PW_WSTRB_REG(0), &rb) != 0 || rb != w0)) {
            fprintf(stderr, "bw_dev_stream: TGEN_PW_WSTRB readback "
                            "mismatch; nothing was launched.\n");
            out->err = -1;
            return -1;
        }
        /* THE BASELINE FOR THE pbeats DIFFERENCE, taken on EVERY stream and
         * not only the partial ones. The counter is free-running since cold
         * reset and survives soft reset, so an absolute reading is not a
         * measurement of this stream — and a FULL-LINE control run after a
         * partial one would otherwise report that other run's total and fail
         * its own "zero partial beats" gate. */
        (void)tgen_pw_readback(h, 1, NULL, &out->pw_pbeats[1]);
        (void)tgen_pw_readback(h, 0, NULL, &out->pw_pbeats[0]);
    }
    if (bw_wr64(h, TGEN_CACHE_HINT_REG, hint) != 0 ||
        bw_wr64(h, TGEN_RATE_REG, tgen_rate_inc_from_mops(per_eng)) != 0 ||
        bw_wr64(h, TGEN_PRESSURE_OPS_REG, 0ull) != 0 ||
        bw_wr64(h, TGEN_PATTERN_REG, BW_WR_PATTERN) != 0 ||
        bw_wr64(h, TGEN_PATTERN_DELTA_REG,
                cfg->is_write ? BW_WR_PATTERN_DELTA : 0ull) != 0 ||
        bw_wr64(h, TGEN_STRIDE_REG, (uint64_t)BW_LINE_BYTES) != 0) {
        out->err = -1;
        return -1;
    }

    /* The two-port launch re-writes the WHOLE config bank per leg, so it needs
     * the same fields as a struct rather than as already-written registers.
     * Built from exactly the values above so the two paths cannot drift: same
     * hint bits, same patterns, same unpaced rate, same zero pressure limit.
     * address/times/stride are filled per task by tgen_dual_split_cfg(). */
    memset(&proto, 0, sizeof(proto));
    proto.cache_hint    = cfg->hint4;
    proto.is_write      = cfg->is_write;
    proto.target_hdm    = cfg->target_hdm;
    proto.d2h_bypass    = cfg->d2h_bypass;
    proto.pattern       = BW_WR_PATTERN;
    proto.pattern_delta = cfg->is_write ? BW_WR_PATTERN_DELTA : 0ull;
    proto.mops          = per_eng;      /* same per-engine cap on both legs */
    proto.pressure_ops  = 0u;
    /* Redundant with the bank write above on the dual path — tgen_write_cfg_regs()
     * arms the same value again per leg — and deliberately so: the two arms
     * must not be able to disagree about which strobe this stream runs. */
    proto.wstrb         = cfg->wstrb;

    /* PORT 0'S OWN PROTOTYPE. Built beside port 1's from the same fields so
     * the pair cannot drift, then overridden on exactly the two that make the
     * row: the direction bit and the hint. The write pattern delta follows the
     * direction rather than the run's, because a read leg must not carry one
     * (it is what tells a reader of the config bank which leg is which) and a
     * write leg must.
     *
     * Everything else — target_hdm, d2h_bypass, the per-engine rate cap, the
     * zero pressure limit — is deliberately SHARED. A split whose two halves
     * disagree about coherence intent or about where the PA lives is not one
     * logical row, and the target_hdm rule in particular is the one that
     * wedges the DCOH when it is got wrong. */
    memset(&proto0, 0, sizeof(proto0));
    if (cfg->p0_own_dir) {
        proto0               = proto;
        proto0.cache_hint    = cfg->p0_hint4;
        proto0.is_write      = cfg->p0_is_write;
        proto0.pattern_delta = cfg->p0_is_write ? BW_WR_PATTERN_DELTA : 0ull;
        proto0.wstrb         = cfg->p0_wstrb;
        p0proto              = &proto0;
    }

    bw_taskgen_init(&g, buf, cfg->loops, cfg->max_times,
                    cfg->window_bytes / BW_LINE_BYTES);
    if (!bw_taskgen_next(&g, &cur))
        return 0;                       /* empty buffer — nothing to measure */

    /* The one DEVICE_READY poll of the whole run. Mid-stream it reads 0 by
     * design (it is gated on the engine being idle), so a queued chain must
     * never consult it again. */
    rc = bw_poll(h, TGEN_DEVICE_READY, 1ull, 1, NULL, BW_POLL_TIMEOUT_NS);
    if (rc != 0) {
        out->err = (rc == -110) ? -110 : -1;
        bw_dev_recover(h, out);
        return -1;
    }

    t_start = bw_mono_ns();
    if (bw_launch_task(h, &cur, dual, &proto, p0proto) != 0) {
        out->err = -1;
        bw_dev_recover(h, out);
        return -1;
    }

    have_next = (cfg->chain == BW_CHAIN_QUEUED) && bw_taskgen_next(&g, &nxt);

    for (;;) {
        uint64_t done = 0;

        /* Queue the follow-on task into the cmd FIFO while the engine is still
         * working on the current one.
         *
         * SINGLE PORT: DATA_FRAME_VALID must read 0 first — the CSR auto-clears
         * it at push time and builds the packet combinationally from the live
         * cfg regs, so overwriting TIMES/ADDRESS before the push would corrupt
         * the task already in flight.
         *
         * TWO PORTS: the same hazard, one register along. The gate is
         * cmd_pending (TGEN_CMD_REG bit 8) rather than DATA_FRAME_VALID,
         * because the command path is TGEN_CMD_REG. The three commands of the
         * next batch (CONFIG_P1, CONFIG_P0, START_BOTH) then sit in the 4-deep
         * CSR->AXI FIFO: while the controller is in CTL_RUN it pops only
         * stop/reset, and the instant the current batch retires and it returns
         * to CTL_IDLE it pops all three back-to-back at 400 MHz. So the requeue
         * gap is removed from the middle of a two-port stream exactly as it is
         * from a single-port one — three queued commands against a FIFO depth
         * of four, which is why the chain does not need a fourth. */
        if (have_next) {
            rc = dual ? (tgen_cmd_settled(h, 0) ? -1 : 0)
                      : bw_poll(h, TGEN_DATA_FRAME_VALID, 1ull, 0, NULL,
                                BW_POLL_TIMEOUT_NS);
            if (rc != 0) {
                out->err = (rc == -110) ? -110 : -1;
                bw_dev_recover(h, out);
                return -1;
            }
            if (bw_launch_task(h, &nxt, dual, &proto, p0proto) != 0) {
                out->err = -1;
                bw_dev_recover(h, out);
                return -1;
            }
        }

        /* Completions drain from the rsp FIFO into the CSR shadow strictly in
         * task order, one at a time (the pop is gated on !rsp_valid), so this
         * word always belongs to `cur`. */
        rc = bw_poll(h, TGEN_LAST_TASK_DONE, 0x7ull, 1, &done,
                     BW_POLL_TIMEOUT_NS);
        if (rc != 0) {
            out->err = (rc == -110) ? -110 : -1;
            bw_dev_recover(h, out);
            return -1;
        }

        if ((done & 0x7ull) != (uint64_t)TGEN_STATUS_SUCCESS) {
            out->err = (int)(done & 0x7ull);
            out->fpga_cycles += (done >> 32);
            if (done & (1ull << 3))
                out->cycles_ovfl = 1;
            bw_record_partial(h, out);
            bw_dev_recover(h, out);   /* ACK + soft reset, plus the queued-task mop-up */
            return -1;
        }

        bw_accumulate(h, dual, out, done, cur.times);

        if (bw_wr64(h, TGEN_TASK_DONE_ACK, 1ull) != 0) {
            out->err = -1;
            bw_dev_recover(h, out);
            return -1;
        }

        if (have_next) {
            /* Already launched above; it becomes the task we now wait on. */
            cur = nxt;
            have_next = bw_taskgen_next(&g, &nxt);
            continue;
        }

        /* SAFE chain, or the queued chain's final task. */
        if (cfg->chain == BW_CHAIN_QUEUED)
            break;

        if (!bw_taskgen_next(&g, &cur))
            break;

        rc = bw_poll(h, TGEN_DEVICE_READY, 1ull, 1, NULL, BW_POLL_TIMEOUT_NS);
        if (rc != 0) {
            out->err = (rc == -110) ? -110 : -1;
            bw_dev_recover(h, out);
            return -1;
        }
        if (bw_launch_task(h, &cur, dual, &proto, p0proto) != 0) {
            out->err = -1;
            bw_dev_recover(h, out);
            return -1;
        }
    }

    t_end = bw_mono_ns();
    out->wall_ns   = (double)(t_end - t_start);
    out->issued_ops = out->completed_ops;

    /* Close the shutter on the success path too. It lands one MMIO round trip
     * after the last completion, so BAT_CYCLES carries a short tail past the
     * stream and tgen_bstat_mops() is a LOWER bound on the achieved rate. That
     * tail is noise on a millisecond-scale stream and the whole disagreement on
     * a 64-op burst — the identities and the per-port stall FRACTIONS are
     * unaffected either way, and they are what the port question is read from. */
    (void)bw_dev_shutter(h, out);

    /* THE W-HANDSHAKE WITNESS, read here and nowhere earlier: both registers
     * cross from the AXI clock domain without a shutter, so they are valid by
     * protocol only while the port is quiescent — which it is, one MMIO round
     * trip after the last completion. pbeats was pre-loaded with its baseline
     * above, so this turns it into the DELTA for this stream. */
    {
        uint64_t w, pb;
        int p, ok;

        /* THE CAPABILITY DECIDES pw_ok, NOT THE READ SUCCEEDING. On an image
         * without the bank every one of these offsets reads 0 — and 0/0 is
         * exactly what a full-line row would legitimately report, so a pw_ok
         * derived from "the MMIO read returned" would mark an image that
         * cannot witness anything as having witnessed it. Probe the ID
         * quietly (the loud refusal already fired before any write, for a
         * partial row) and let that be the answer. */
        ok = tgen_pw_supported(h);
        for (p = 0; ok && p < 2; p++) {
            if (tgen_pw_readback(h, p, &w, &pb) != 0) { ok = 0; break; }
            out->pw_witness[p] = w;
            out->pw_pbeats[p]  = (pb - out->pw_pbeats[p]) & TGEN_PW_PBEATS_MASK;
        }
        if (!ok) {
            out->pw_witness[0] = out->pw_witness[1] = 0;
            out->pw_pbeats[0]  = out->pw_pbeats[1]  = 0;
        }
        out->pw_ok = ok;
    }

    /* Hand the strobe bank back to FULL LINE, for the same reason the stride is
     * restored below: it is sticky past the task, past a soft reset and past
     * process exit, and the next tool's ordinary full-line write would silently
     * become a partial one with a clean SUCCESS. */

    (void)bw_wr64(h, TGEN_PW_WSTRB_REG(1), TGEN_WSTRB_FULL);
    (void)bw_wr64(h, TGEN_PW_WSTRB_REG(0), TGEN_WSTRB_FULL);

    /* Hand the config bank back with the SINGLE-port stride. The two-port legs
     * leave TGEN_STRIDE at 128, and every config register is sticky past the
     * task, past a soft reset and past process exit. Any later tool that does a
     * bare legacy launch — TIMES + ADDRESS + DATA_FRAME_VALID, without
     * rewriting the bank — would then walk every OTHER line and report a
     * perfectly clean SUCCESS for half the working set it named. Same class of
     * bug as the leaked TGEN_RATE cap, and the same
     * cure: the run that changed it puts it back. */
    if (dual)
        (void)bw_wr64(h, TGEN_STRIDE_REG, (uint64_t)BW_LINE_BYTES);
    return 0;
}

/* ---- (B) TGEN self-report trace window ----------------------------------- */
/*
 * SAMPLED, NOT COMPLETE. The device ring holds 1024 beats (= 512 ops) and the
 * host pop path costs ~4 MMIO round trips per beat (STATUS, DATA_LO, DATA_HI,
 * BEAT_DONE) — roughly 4 us, against a device that retires an op every few
 * tens of ns when pipelined. So this captures a window at the START of the
 * run and then falls permanently behind; the ring overwrites silently, with
 * no drop counter on this frame. Treat the percentiles as a sample of early
 * ops, never as the distribution over the whole stream.
 */

struct bw_trace {
    tgen_handle_t *h;
    bw_beat_t     *beats;
    size_t         max_beats;
    size_t         nbeats;
    uint64_t       overflow;   /* beats seen after the array filled */
    uint32_t       last_seq;
    volatile int   stop;
    pthread_t      th;
    int            running;
};

static void *bw_trace_thread(void *arg)
{
    struct bw_trace *t = (struct bw_trace *)arg;

    for (;;) {
        uint64_t status = 0, lo = 0, hi = 0;
        uint32_t seq;
        tgen_evt_t ev;

        if (bw_rd64(t->h, TGEN_TRACE_STATUS, &status) != 0) {
            fprintf(stderr, "[bw_trace] TRACE_STATUS read failed\n");
            return NULL;
        }

        seq = (uint32_t)(status >> CLST_STATUS_SEQ_SHIFT);
        /* The seq guard matters: BEAT_DONE takes a few CSR cycles to clear
         * beat_valid, so a fast re-read can see the beat we just popped. */
        if (!(status & (1ull << CLST_STATUS_BEAT_VALID_BIT)) ||
            seq == t->last_seq) {
            if (t->stop)
                return NULL;
            continue;
        }

        if (bw_rd64(t->h, TGEN_TRACE_DATA_LO, &lo) != 0 ||
            bw_rd64(t->h, TGEN_TRACE_DATA_HI, &hi) != 0) {
            fprintf(stderr, "[bw_trace] TRACE_DATA read failed\n");
            return NULL;
        }
        t->last_seq = seq;
        (void)bw_wr64(t->h, TGEN_TRACE_BEAT_DONE, 1ull);

        tgen_trace_decode(lo, hi, &ev);
        if (t->nbeats < t->max_beats) {
            t->beats[t->nbeats].ts    = ev.ts;
            t->beats[t->nbeats].op_id = ev.op_id;
            t->beats[t->nbeats].kind  = (ev.kind == TGEN_EV_DONE)
                                        ? BW_BEAT_DONE : BW_BEAT_ISSUE;
            t->nbeats++;
        } else {
            t->overflow++;
        }
    }
}

bw_trace_t *bw_trace_start(tgen_handle_t *h, size_t max_beats)
{
    struct bw_trace *t;

    if (!h || max_beats == 0)
        return NULL;

    t = calloc(1, sizeof(*t));
    if (!t)
        return NULL;
    t->beats = calloc(max_beats, sizeof(*t->beats));
    if (!t->beats) {
        free(t);
        return NULL;
    }
    t->h         = h;
    t->max_beats = max_beats;

    /* The trace ring only pushes while the shared 48-bit timeline is running
     * (traffic_generator_axi.sv gates trace_push on global_running), and the
     * reset re-zeroes both the timer and the readout so every beat is stamped
     * on one timebase. */
    if (clst_global_reset(&h->mem) != 0 || clst_global_start(&h->mem) != 0) {
        fprintf(stderr, "[bw_trace] failed to start the shared timeline\n");
        free(t->beats);
        free(t);
        return NULL;
    }

    if (pthread_create(&t->th, NULL, bw_trace_thread, t) != 0) {
        fprintf(stderr, "[bw_trace] pthread_create: %s\n", strerror(errno));
        (void)clst_global_stop(&h->mem);
        free(t->beats);
        free(t);
        return NULL;
    }
    t->running = 1;
    return t;
}

int bw_trace_stop(bw_trace_t *t, double *out_p50, double *out_p95,
                  double *out_p99, size_t *out_pairs)
{
    uint64_t *lat;
    size_t cap, npairs = 0;
    double p50 = 0.0, p95 = 0.0, p99 = 0.0;

    if (!t)
        return -1;

    t->stop = 1;
    if (t->running)
        pthread_join(t->th, NULL);
    t->running = 0;

    cap = t->nbeats / 2 + 1;
    lat = calloc(cap, sizeof(*lat));
    if (!lat)
        fprintf(stderr, "[bw_trace] out of memory for %zu latencies\n", cap);
    else
        npairs = bw_pair_latencies(t->beats, t->nbeats, lat, cap);

    /* bw_percentile sorts in place, so the later calls see a sorted array. */
    if (lat && npairs) {
        p50 = bw_ticks_to_ns(bw_percentile(lat, npairs, 50.0));
        p95 = bw_ticks_to_ns(bw_percentile(lat, npairs, 95.0));
        p99 = bw_ticks_to_ns(bw_percentile(lat, npairs, 99.0));
    }

    if (out_p50)
        *out_p50 = p50;
    if (out_p95)
        *out_p95 = p95;
    if (out_p99)
        *out_p99 = p99;
    if (out_pairs)
        *out_pairs = npairs;

    if (t->overflow)
        fprintf(stderr, "[bw_trace] %llu beats dropped after the buffer "
                "filled (window is a sample, not full coverage)\n",
                (unsigned long long)t->overflow);

    (void)clst_global_stop(&t->h->mem);
    free(lat);
    free(t->beats);
    free(t);
    return 0;
}

/* ---- (C) AXI valid/ready duty sampler ------------------------------------ */
/*
 * TGEN_DBG_AXI_CHAN is a live snapshot, 2FF-synchronized per bit, so
 * individual bits can be skewed by a cycle relative to each other. It is
 * only meaningful as a statistic over many samples, never as a protocol
 * decision. What it buys us: "valid asserted while ready is low" separates
 * "the generator cannot keep the link busy" from "the CXL IP / DCOH is
 * backpressuring the generator".
 */

struct bw_axi {
    tgen_handle_t *h;
    unsigned       period_us;
    volatile int   stop;
    pthread_t      th;
    int            running;
    uint64_t       nsamples;
    uint64_t       ar_valid, ar_stall;
    uint64_t       aw_valid, aw_stall;
    uint64_t       w_stall,  r_valid;
};

static void *bw_axi_thread(void *arg)
{
    struct bw_axi *a = (struct bw_axi *)arg;
    struct timespec period;

    period.tv_sec  = (time_t)(a->period_us / 1000000u);
    period.tv_nsec = (long)(a->period_us % 1000000u) * 1000L;

    while (!a->stop) {
        uint64_t v = 0;

        if (bw_rd64(a->h, TGEN_DBG_AXI_CHAN, &v) != 0) {
            fprintf(stderr, "[bw_axi] DBG_AXI_CHAN read failed\n");
            return NULL;
        }
        a->nsamples++;
        if (v & BW_AXI_ARVALID) {
            a->ar_valid++;
            if (!(v & BW_AXI_ARREADY))
                a->ar_stall++;
        }
        if (v & BW_AXI_AWVALID) {
            a->aw_valid++;
            if (!(v & BW_AXI_AWREADY))
                a->aw_stall++;
        }
        if ((v & BW_AXI_WVALID) && !(v & BW_AXI_WREADY))
            a->w_stall++;
        if (v & BW_AXI_RVALID)
            a->r_valid++;

        if (a->period_us)
            nanosleep(&period, NULL);
    }
    return NULL;
}

bw_axi_t *bw_axi_start(tgen_handle_t *h, unsigned period_us)
{
    struct bw_axi *a;

    if (!h)
        return NULL;

    a = calloc(1, sizeof(*a));
    if (!a)
        return NULL;
    a->h         = h;
    a->period_us = period_us;

    if (pthread_create(&a->th, NULL, bw_axi_thread, a) != 0) {
        fprintf(stderr, "[bw_axi] pthread_create: %s\n", strerror(errno));
        free(a);
        return NULL;
    }
    a->running = 1;
    return a;
}

int bw_axi_stop(bw_axi_t *a, bw_axi_res_t *out)
{
    if (!a)
        return -1;

    a->stop = 1;
    if (a->running)
        pthread_join(a->th, NULL);
    a->running = 0;

    if (out) {
        double n = (double)a->nsamples;

        memset(out, 0, sizeof(*out));
        out->nsamples = a->nsamples;
        if (a->nsamples) {
            out->ar_valid = (double)a->ar_valid / n;
            out->ar_stall = (double)a->ar_stall / n;
            out->aw_valid = (double)a->aw_valid / n;
            out->aw_stall = (double)a->aw_stall / n;
            out->w_stall  = (double)a->w_stall  / n;
            out->r_valid  = (double)a->r_valid  / n;
        }
    }

    free(a);
    return 0;
}
