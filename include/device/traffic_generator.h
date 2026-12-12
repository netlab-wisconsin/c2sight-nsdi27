/**
 * File: include/device/traffic_generator.h
 * Author: Peichen Guo
 * Email: pguo36@wisc.edu
 * Date: 2025-10-21
 * Description:
 *   Host API for the FPGA traffic generator slave at BAR2 offset 0x0200.
 *   Register map and FSM semantics match traffic_generator_pkg.sv /
 *   traffic_generator.sv in the FPGA design tree.
 *
 * IMPORTANT — access width:
 *   All registers are 64-bit and 8-byte aligned. The host MUST use 64-bit
 *   (8-byte) MMIO accesses (avmm_mem_read64 / avmm_mem_write64) for every
 *   register in this module. 32-bit sub-word accesses to 4-byte-offset
 *   addresses cause the PCIe-to-AVMM bridge to set byteenable=0xF0, which
 *   masks out bit[0] of the FPGA readdata and silently drops writes.
 */
#ifndef __TRAFFIC_GENERATOR_H__
#define __TRAFFIC_GENERATOR_H__

#include <stdint.h>
#include <stddef.h>   /* size_t — tgen_bstat_check_identities()'s @why_len */
#include "device/avmm.h"

/* ---- BAR / address constants -------------------------------------------- */

#define TGEN_BAR_IDX   2          /* BAR2 — same as every other AVMM slave   */
#define TGEN_BASE      0x0200u    /* BAR offset of the traffic-generator slave */

/* ---- Register offsets (relative to BAR base) — all 64-bit, 8-byte aligned */

/* Data frame registers */
#define TGEN_ADDRESS_REG        (TGEN_BASE + 0x00u)  /* 64-bit start address          */
#define TGEN_PATTERN_REG        (TGEN_BASE + 0x08u)  /* 64-bit write pattern          */
#define TGEN_PATTERN_DELTA_REG  (TGEN_BASE + 0x10u)  /* 64-bit pattern delta          */
#define TGEN_MODE_REG           (TGEN_BASE + 0x18u)  /* 64-bit: issue-mode bits       */
#define TGEN_TIMES_REG          (TGEN_BASE + 0x20u)  /* 64-bit: [31:0] request count  */
#define TGEN_STRIDE_REG         (TGEN_BASE + 0x28u)  /* 64-bit: [31:0] stride (bytes) */
#define TGEN_CACHE_HINT_REG     (TGEN_BASE + 0x30u)  /* 64-bit: [11:0] cache hint     */
#define TGEN_RATE_REG           (TGEN_BASE + 0x38u)  /* 64-bit: [31:0] issue-rate cap */
#define TGEN_CMD_REG            (TGEN_BASE + 0x40u)  /* 64-bit: [2:0]  command kind   */

/* Port-0 completion readback (fpga_spec §4.11). Port 1 keeps the historical
 * TGEN_LAST_TASK_DONE / TGEN_DBG_* registers, so nothing that predates the
 * second engine has to move. */
#define TGEN_P0_STATUS          (TGEN_BASE + 0x48u)  /* like TGEN_LAST_TASK_DONE      */
#define TGEN_P0_COUNTERS        (TGEN_BASE + 0x50u)  /* [63:32] resp, [31:0] req      */
#define TGEN_P0_CURR_ADDR       (TGEN_BASE + 0x58u)  /* allocation cursor             */

/* Active-set pressure op limit (fpga_spec §4.12). Read ONLY when
 * TGEN_MODE_PRESSURE is set; an ordinary task ignores it entirely. Sticky like
 * every other config register — see the TGEN_MODE_PRESSURE note below for why
 * the driver programs it on every launch instead of only in pressure mode. */
#define TGEN_PRESSURE_OPS_REG   (TGEN_BASE + 0x60u)  /* 64-bit: [31:0] op limit       */

/* ---- Global AXI outstanding window (device_admission ds 2026-09-08 §2) ----
 *
 * THE THREE FREE SLOTS in the 0x200-0x2FF range, which is otherwise full at
 * 0x2F8 (TGEN_BSTAT_VAL). 0x268/0x270/0x278 sit in the gap between
 * TGEN_PRESSURE_OPS_REG (0x260) and TGEN_DATA_FRAME_VALID (0x280); verified
 * on the 2026-08-22 bitstream to read back 0, which is what makes the
 * capability probe below safe on an image that has no limiter.
 *
 * N IS GLOBAL, NOT PER PORT. Both engines share one credit pool: with N = 1
 * and two active ports there is ONE request in flight and the arbiter
 * alternates. A per-port cap plotted as a global one is the single easiest
 * way to misread this experiment, so the driver never exposes a per-port
 * value.
 *
 *   CTRL   [15:0]  max_outstanding, 0 = LIMITER BYPASSED (legacy open loop)
 *   CAP    [15:0]  magic "WN"  [23:16] version  [31:24] N width in bits
 *          [39:32] credit_return_policy (0 = next_cycle)
 *   STATUS [15:0]  live O   [31:16] live R   [47:32] interval max O
 *          [48]    sticky limiter underflow  [49] drained (O == R == 0)
 */
#define TGEN_WINDOW_CTRL_REG    (TGEN_BASE + 0x68u)  /* RW: [15:0] N, 0 = off */
#define TGEN_WINDOW_CAP_REG     (TGEN_BASE + 0x70u)  /* RO: capability header */
#define TGEN_WINDOW_STATUS_REG  (TGEN_BASE + 0x78u)  /* RO: live O / R / max  */
#define TGEN_WINDOW_CAP_MAGIC   0x574Eu              /* 'W','N'               */
#define TGEN_WINDOW_N_MAX       4095u                /* 12 b of credit state  */

/* Control registers */
#define TGEN_DATA_FRAME_VALID   (TGEN_BASE + 0x80u)  /* 64-bit: write 1 to launch     */
#define TGEN_DEVICE_READY       (TGEN_BASE + 0x88u)  /* 64-bit: [0]=1 when FSM idle   */
#define TGEN_LAST_TASK_DONE     (TGEN_BASE + 0x90u)  /* 64-bit: [2:0] status          */
#define TGEN_TASK_DONE_ACK      (TGEN_BASE + 0x98u)  /* 64-bit: write 1 to ACK        */

/* Debug registers (§4.7) — all read-only 64-bit snapshots of live signals */
#define TGEN_DBG_STATE          (TGEN_BASE + 0xA0u)
#define TGEN_DBG_COUNTERS       (TGEN_BASE + 0xA8u)
#define TGEN_DBG_CURR_ADDR      (TGEN_BASE + 0xB0u)
#define TGEN_DBG_AXI_CHAN       (TGEN_BASE + 0xB8u)

/* TGEN_DBG_STATE field layout:
 *   [2:0]  task_state   — 0=IDLE 1=EXEC_REQ 2=WAIT_RESP 3=DONE 4=ERROR
 *   [3]    is_write_task
 *   [5:4]  error_resp   — AXI bresp/rresp that caused TASK_ERROR
 *   [63:32] current_id  — AXI ID of last request issued
 */

/* TGEN_LAST_TASK_DONE field layout:
 *   [2:0]   status      — 3-bit completion code (see tgen_status_t)
 *   [3]     cycles_ovfl — 1 if the cycle counter saturated at 0xFFFFFFFF
 *   [63:32] last_task_cycles — 32-bit cycle count of the most recent task,
 *                              measured in the PLD-clock domain (see
 *                              TGEN_TIMER_HZ). Counts from IDLE→EXEC_REQ to
 *                              the final WAIT_RESP→DONE/ERROR transition
 *                              (inclusive of the follow-up read phase in
 *                              write-read mode). Cleared on TASK_DONE_ACK.
 */

/* Clock the FPGA-side latency timer counts in.
 *
 * Used by tgen_cycles_to_ns() to convert TGEN_LAST_TASK_DONE[63:32] into
 * nanoseconds. A mismatch here just rescales the reported latency; it does
 * not affect correctness of the test itself. If the FPGA build is rebuilt
 * against a different clock domain, update this constant to match.
 */
#define TGEN_TIMER_HZ           400000000ULL  /* 400 MHz ip2hdm_clk (PLD)   */

/* TGEN_DBG_AXI_CHAN field layout (matches the RTL packing in
 * traffic_generator.sv; *ready is in the lower bit of each pair):
 *   [0]  awready  [1]  awvalid  [2]  wready  [3]  wvalid
 *   [4]  bready   [5]  bvalid
 *   [32] arready  [33] arvalid  [34] rready  [35] rvalid
 */

/* Soft reset (§4.8) — self-clearing; config registers are preserved */
#define TGEN_SOFT_RESET         (TGEN_BASE + 0xC0u)  /* 64-bit: write 1 to reset FSM  */

/* TGEN_CACHE_HINT_REG field layout (12 b used):
 *   bits[3:0]  — phase-1 hint, forwarded to a{r,w}user[3:0]
 *   bit [4]    — direction: 0 = read, 1 = write
 *   bit [5]    — do_followup_rd: in a write task, after the write phase
 *                completes, issue a single read at cfg_address using
 *                bits[11:8] as the read hint and time the whole sequence
 *                end-to-end. Only honored when [4]=1 and TGEN_TIMES==1;
 *                silently ignored otherwise.
 *   bit [6]    — target_hdm: forwarded to a{r,w}user[5]. Required by
 *                Intel R-Tile CXL IP User Guide §2.2.2.4 when the
 *                request address falls inside the device's HDM range.
 *                0 = host-attached memory; 1 = HDM. Misdriving this bit
 *                wedges the DCOH MSHR (see doc/hdm_wedge_issue.md).
 *   bit [7]    — d2h_bypass: forwarded to a{r,w}user[4] (D2HReq control).
 *                0 = host bias (what this bit was hard-wired to before the
 *                2026-08-13 bitstream); 1 = device bias, i.e. the device
 *                resolves coherence locally instead of asking the host.
 *
 *                MEANINGFUL ONLY FOR HDM PAs, AND THE RTL DOES NOT CHECK
 *                THAT. Unlike target_hdm, a wrong d2h_bypass does not wedge
 *                the IP, so there is nothing for the hardware to protect and
 *                it protects nothing: the one bit-7 rule in silicon is that
 *                pressure mode refuses a launch that sets it. Two duties are
 *                the HOST's, and neither is verifiable from the host side:
 *                  1. Set it only on a PA already PROVEN to lie inside the
 *                     device HDM range — the same proof that gates
 *                     target_hdm=1 — and set both bits together.
 *                  2. Call tgen_ext_flush_dev() AFTER the run, before the
 *                     host or any later host-bias task touches that range.
 *                     Device-bias lines left valid or dirty in the DCOH can
 *                     corrupt HDM coherency (Intel R-Tile CXL IP User Guide
 *                     §2.2.2.3, p20). A setup-time flush does NOT cover this:
 *                     the residue is created by the timed run itself.
 *                Proof that the mode engaged is the device's own trace beat
 *                (tgen_evt_t.d2h_bypass, packed bit [60]), never a latency
 *                delta.
 *   bits[11:8] — follow-up read hint, forwarded to aruser[3:0] in the
 *                read phase of a write-read task.
 *
 * Full encoding documented in doc/fpga_spec.md §4.5.
 */
#define TGEN_HINT_WRITE_BIT       (1u << 4)
#define TGEN_HINT_FOLLOWUP_RD_BIT (1u << 5)
#define TGEN_HINT_TARGET_HDM_BIT  (1u << 6)
#define TGEN_HINT_D2H_BYPASS_BIT  (1u << 7)
#define TGEN_HINT_RD_HINT_SHIFT   8u
#define TGEN_HINT_RD_HINT_MASK    0xFu

/* Read hints — hint4 value for tgen_run_read() / is_write=0
 * (aruser[3:0] encoding; see host_guide.md §4.5 "Read hints")
 */
#define TGEN_HINT_RD_NC         0x0u  /* RdCurr on miss; no DCOH alloc      */
#define TGEN_HINT_RD_SHARED     0x1u  /* RdShared on miss; fill DCOH in S   */
#define TGEN_HINT_RD_OWNED      0x2u  /* RdOwn on miss/S-upgrade; fill E/M  */

/* Write hints — hint4 value for tgen_run_write() / is_write=1
 * (awuser[3:0] encoding; see host_guide.md §4.5 "Write hints")
 * Note: this generator hard-wires wstrb=all-ones, so only full-line
 * paths apply (WOWrInvF, RdOwnNoData, ItoMWr).
 */
#define TGEN_HINT_WR_NC         0x0u  /* WOWrInvF (full line); no alloc     */
#define TGEN_HINT_WR_OWNED      0x1u  /* RdOwnNoData/RdOwn; DCOH → M        */
#define TGEN_HINT_WR_NC_PUSH    0x2u  /* ItoMWr; push full line to host LLC */

/* Extended operations — encoded on awuser[3:0]; no data beat is sent.
 * Use is_write=1 (TGEN_HINT_WRITE_BIT set); TGEN_PATTERN / wdata ignored.
 * (see host_guide.md §4.5 "Extended operations")
 */
#define TGEN_HINT_EXT_BARRIER       0x3u  /* Write barrier; internal to CXL IP  */
#define TGEN_HINT_EXT_FLUSH_LINE    0x4u  /* Flush single DCOH cache line       */
#define TGEN_HINT_EXT_FLUSH_HOST    0x5u  /* Flush entire DCOH host cache       */
#define TGEN_HINT_EXT_FLUSH_DEV     0x6u  /* Flush entire DCOH device cache (T2)*/

/* ---- TGEN_MODE_REG (issue-mode bits, sticky like other cfg regs) ---------
 *
 * Default 0 = the original parallel, no-fence behavior.
 *
 *   [0] TGEN_MODE_SERIALIZE     — gate every AR/AW until prior response is
 *                                 in (req_counter == resp_counter). Single
 *                                 outstanding request; gives per-op latency
 *                                 instead of MSHR-pipelined throughput.
 *   [1] TGEN_MODE_FENCE_WRITES  — after every committed user write, inject
 *                                 one Write-Barrier extended op
 *                                 (awuser[3:0]=TGEN_HINT_EXT_BARRIER) before
 *                                 the next normal write. Implies write-side
 *                                 serialization (you can't meaningfully fence
 *                                 between overlapped writes). No effect on
 *                                 read tasks — this IP has no read-barrier
 *                                 op. last_task_cycles INCLUDES the time
 *                                 spent in fences.
 *   [3] TGEN_MODE_PRESSURE      — active-set pressure. TGEN_TIMES STOPS BEING
 *                                 AN OP COUNT and becomes the active-set SIZE:
 *                                 the engine reads address + i*stride for i in
 *                                 [0, TIMES-1] and WRAPS instead of stopping.
 *                                 The op count moves to TGEN_PRESSURE_OPS —
 *                                 0 = manual (wrap forever; the only exits are
 *                                 STOP_BOTH / SOFT_RESET / an AXI error, and
 *                                 the terminus is TGEN_STATUS_STOPPED, not an
 *                                 error), >0 = finite (stop after that many
 *                                 ops, terminus TGEN_STATUS_SUCCESS).
 *                                 Read-only, host-attached, single active set:
 *                                 the RTL REFUSES the launch (with
 *                                 TGEN_STATUS_REFUSED, before any AR is
 *                                 issued) for a write, a follow-up read,
 *                                 target_hdm, d2h_bypass, a hint above
 *                                 RD_OWNED, stride 0 or not 64 B aligned,
 *                                 TIMES 0, SERIALIZE, FENCE_WRITES, the
 *                                 retired bit 2, or a running unified trace.
 *                                 Full table: doc/fpga_spec.md §4.12.
 *
 * Bits compose: SERIALIZE|FENCE_WRITES is the slowest, strictest mode.
 */
#define TGEN_MODE_SERIALIZE         (1u << 0)
#define TGEN_MODE_FENCE_WRITES      (1u << 1)
/* Bit 2 is RETIRED (was dual_port_en, a shared allocator inside one issuer).
 * Ports are now selected by CONFIG_P1 / CONFIG_P0 + START_BOTH. Do not reuse
 * the bit: an old binary that still sets it must stay inert.
 *
 * It has a NAME only because the pressure guard has to refuse it by name — the
 * RTL keeps TGEN_MODE_RETIRED_BIT for exactly the same reason, so that the bit
 * cannot quietly acquire a second meaning by being ignored in the new mode.
 * Never set it. */
#define TGEN_MODE_RETIRED           (1u << 2)
#define TGEN_MODE_PRESSURE          (1u << 3)
/* Every bit the CSR stores. TGEN_MODE_WIDTH is 4 in the RTL and the write is
 * masked to [3:0], so anything above this is silently dropped rather than
 * rejected — which is why the pressure mirror refuses it host-side. */
#define TGEN_MODE_ALL               0xFu

/* THE STICKY-CONFIG RULE — FOUR REGISTER GROUPS, NOT ONE.
 *
 * TGEN_MODE, TGEN_RATE and TGEN_PRESSURE_OPS all survive a task, a soft reset
 * (tgen_reset() preserves the config bank by design) and a process exit.
 * traffic_generator_csr.sv clears them only on the hard `!reset_n` branch, and
 * the CSR copies all three into EVERY command packet, including the legacy
 * DATA_FRAME_VALID launch. So each of the three is a way for one run to change
 * what the NEXT run measures — in another process, possibly days later:
 *
 *   MODE[3]        turns the next ORDINARY batch into an infinite pressure run
 *                  (if PRESSURE_OPS is 0) or gets it refused (if it is a write,
 *                  HDM-targeted, serialized, ...). The loudest of the three.
 *   TGEN_RATE      throttles the next batch to a cap nobody asked for.
 *                  `traffic_generator_engine.sv:238` computes
 *                  `pace_off = (cfg_rate_inc == '0)` with NO mode qualifier, so
 *                  a cap left behind by a paced pressure run applies to plain
 *                  tasks too. This is the SILENT one: the batch succeeds, the
 *                  iMC miss witness still reads 1.00/op, and the only symptom
 *                  is a bandwidth number that is simply too low.
 *   PRESSURE_OPS   inert while MODE[3] is clear, but it arms the moment
 *                  anything sets bit 3.
 *
 * Two consequences, both binding:
 *   - Every pressure helper clears ALL THREE on both the success and the
 *     failure return path — that is tgen_pressure_disarm(), and it is the one
 *     place the list lives. An early return that skips it leaves the footgun
 *     armed for whatever runs next.
 *   - The ordinary launch paths write TGEN_RATE and TGEN_PRESSURE_OPS
 *     explicitly (normally 0/unpaced) on EVERY task, from
 *     tgen_config_t.mops / .pressure_ops, so neither a cap nor a limit left
 *     behind by a pressure run can leak into a task that did not ask for one.
 *     That is why both are written unconditionally rather than only when the
 *     caller wants a nonzero value.
 *
 * FOURTH ENTRY, ADDED WITH THE WALKER: the per-port walker bank —
 * TGEN_WALK_BASE, the 16 TGEN_WALK_BASIS_j and TGEN_WALK_CTRL — is sticky in
 * exactly the same way (fpga_spec §4.13.6). Its failure mode is the worst of
 * the four because it does not break the run that leaked it:
 *
 *   walk_en        turns the NEXT process's plain stride task into a walk of
 *                  whatever address family this process left in the bank. The
 *                  task completes, the op count is right, the latency is
 *                  plausible — and every address was somewhere else. There is
 *                  no error and no counter that disagrees.
 *
 * So every launch path writes TGEN_WALK_CTRL for the port it is arming, on
 * every task, unconditionally: tgen_walk_write_bank() writes CTRL = 0 when
 * walk.en is 0. A zero-initialised tgen_config_t therefore DISARMS the
 * walker, which is what every caller written before it existed does by
 * construction. tgen_pressure_disarm(), the owner-death guard and the smoke
 * tests' recovery ladder all clear both banks' CTRL as well.
 *
 * FIFTH ENTRY, ADDED WITH PARTIAL WRITES: TGEN_PW_WSTRB, the per-port AXI byte
 * strobe. Same shape and the same failure mode as walk_en, one level worse in
 * consequence:
 *
 *   a leaked mask   turns the NEXT process's FULL-LINE write into a PARTIAL
 *                   one. The task completes, the op count is right, the
 *                   latency is plausible — and the IP emitted WOWrInv where
 *                   the row says WOWrInvF, so the number is filed under an
 *                   opcode that never ran and 56 of the 64 bytes still hold
 *                   whatever was there before.
 *
 * So it is written on every launch path too, from tgen_config_t.wstrb, with
 * 0 resolving to all-ones. tgen_pressure_disarm() and the recovery ladder
 * restore both banks to full line. */

/* ---- Command kinds (TGEN_CMD_REG) — fpga_spec §4.11 ----------------------
 * A write enqueues the kind with the CURRENT contents of the config registers
 * as its payload, which is why there is only one config bank for two ports:
 * program regs -> CONFIG_P1 -> reprogram regs -> CONFIG_P0 -> START_BOTH.
 * Hand-synced with traffic_generator_pkg.sv tgen_cmd_kind_e.
 */
typedef enum {
    TGEN_CMD_LAUNCH_LEGACY = 0, /* config+start port 1 alone; what
                                 * TGEN_DATA_FRAME_VALID enqueues        */
    TGEN_CMD_CONFIG_P1     = 1, /* arm port 1; no completion is produced */
    TGEN_CMD_CONFIG_P0     = 2, /* arm port 0; no completion is produced */
    TGEN_CMD_START_BOTH    = 3, /* start every armed port on one edge    */
    TGEN_CMD_STOP_BOTH     = 4, /* graceful: stop issuing, then drain    */
    TGEN_CMD_RESET_BOTH    = 5, /* clear state, PRESERVE the ID counters */
} tgen_cmd_kind_t;

/* ---- Task completion status --------------------------------------------- */

typedef enum {
    TGEN_STATUS_INVALID = 0,   /* no task, still running, or port not armed */
    TGEN_STATUS_SUCCESS = 1,   /* all responses came back OKAY          */
    TGEN_STATUS_STOPPED = 2,   /* STOP_BOTH terminus: drained, not an error */
    TGEN_STATUS_REFUSED = 3,   /* command refused (see fpga_spec §4.11)  */
    TGEN_STATUS_SLVERR  = 5,   /* SLVERR on a b- or r-response          */
    TGEN_STATUS_DECERR  = 7,   /* DECERR on a b- or r-response          */
} tgen_status_t;

/* ---- Issue-rate cap ------------------------------------------------------
 * TGEN_RATE_REG holds a fixed-point token increment, not a rate:
 *     inc = rate_ops_per_s * 2^24 / PLD_CLK_HZ
 * PER ENGINE. One port's ceiling is one token per cycle = 400 Mops/s, so an
 * aggregate 0-800 comes from splitting a total across the two ports. 0 is
 * "unpaced"; a value above one token per cycle is clamped by the RTL.
 *
 * The cap is an UPPER BOUND on offered load, never a promise: always read the
 * achieved rate back from the batch stats (BSTAT_BAT_OPS_ISSUED /
 * BSTAT_BAT_CYCLES). A row where achieved sits well below the cap IS the
 * result — it says the bottleneck is downstream of the generator.
 */
#define TGEN_PLD_CLK_HZ         400000000.0
#define TGEN_RATE_FRAC_BITS     24
#define TGEN_RATE_MAX_MOPS      400.0    /* one token/cycle, per engine */

/**
 * tgen_rate_inc_from_mops - The TGEN_RATE_REG token increment for a rate.
 *
 * @mops: per-engine offered-load cap in Mops/s. <= 0 (and NaN) mean UNPACED
 *        and return 0, which is what the RTL reads as "no cap".
 *
 * Pure: no MMIO, no handle — so tests/unit can pin the conversion against the
 * real code instead of against a re-typed copy of the formula. It exists for
 * exactly the reason tgen_pack_hint_reg() does: the arithmetic used to live
 * inline inside tgen_set_rate_mops(), which ends in a register write, so the
 * only way to test it was to write it out a second time in the test — and two
 * copies of an expression with no compile error on divergence is the shape of
 * the bug that lost hint bit 7.
 *
 * ROUNDED, NOT TRUNCATED, and a nonzero cap never rounds down to 0: at
 * ~24 ops/s per LSB, truncation would bias every programmed cap low, and a cap
 * that reached 0 would mean "unpaced" — the opposite of what was asked for.
 */
uint64_t tgen_rate_inc_from_mops(double mops);

/* ---- Walker: per-engine (CHA x set) address banks — fpga_spec §4.13 ------
 *
 * HAND-SYNCED WITH traffic_generator_pkg.sv `TGEN_WALK_*`. Every constant
 * below has a counterpart there; a divergence does not fail to compile, it
 * silently addresses the wrong register or decodes the wrong field.
 *
 * WHAT IT IS. Each engine's address source can be switched from the stride
 * cursor (TGEN_ADDRESS + i*TGEN_STRIDE) to a walker: a counter driving a
 * constant AND-XOR tree, so the i-th address the engine consumes is
 *
 *     addr(i) = BASE ^ XOR_{ j < m, code(i)[j] } K_j
 *     code(i) = gray ? i ^ (i >> 1) : i
 *
 * i.e. it enumerates the XOR-affine subspace BASE + span{K_0..K_{m-1}}, which
 * is exactly the shape of "every line in this 1 GiB window that homes to CHA
 * X and lands in set Y". The RTL knows nothing about slice hashing or set
 * indices — the host solves for the masks in L0 (include/platform/plat_walk.h)
 * and this layer only carries them. Retargeting the walker at a different
 * structure changes the host's masks and no RTL.
 *
 * THE ONE INVARIANT: the i-th address consumed by a handshake equals
 * plat_walk_addr(BASE, K, m, i, gray). Everything the hardware offers to test
 * it — TGEN_WALK_STATUS.cnt, TGEN_WALK_ADDR_RB, TGEN_WALK_ACC and the two
 * shadow run modes — comes back to that one equality.
 *
 * Host operating manual, including the bring-up ladder: doc/tgen_walker_host_guide.md
 */

/* One bank per engine; @p is the same port index as TGEN_CMD_CONFIG_Pp, so
 * p == 1 is aximm1 (the legacy port) and p == 0 is aximm0. */
#define TGEN_WALK_BANK(p)         (0x0400u + 0x100u * (unsigned)(p))
#define TGEN_WALK_BASE_REG(p)     (TGEN_WALK_BANK(p) + 0x00u)  /* RW a0        */
#define TGEN_WALK_BASIS_REG(p,j)  (TGEN_WALK_BANK(p) + 0x08u + 8u * (unsigned)(j))
#define TGEN_WALK_CTRL_REG(p)     (TGEN_WALK_BANK(p) + 0x88u)  /* RW, sticky   */
#define TGEN_WALK_STEP_REG(p)     (TGEN_WALK_BANK(p) + 0x90u)  /* WO pulse     */
#define TGEN_WALK_STATUS_REG(p)   (TGEN_WALK_BANK(p) + 0x98u)  /* RO cnt+cfg   */
#define TGEN_WALK_ADDR_RB_REG(p)  (TGEN_WALK_BANK(p) + 0xA0u)  /* RO addr(n-1) */
#define TGEN_WALK_ACC_REG(p)      (TGEN_WALK_BANK(p) + 0xA8u)  /* RO digest    */
#define TGEN_WALK_ID_REG(p)       (TGEN_WALK_BANK(p) + 0xB0u)  /* RO capability*/

#define TGEN_WALK_NBASIS          16      /* basis registers per bank          */
#define TGEN_WALK_NPORT           2       /* banks that exist                  */

/* ---- Partial write: the AXI byte strobe (fpga_spec §4.14) ----------------
 * Design: doc/specs/2026-09-10-partial-write-paths-lat-bw-ds.zh.md.
 *
 * The engine used to tie WSTRB to all-ones, so the only write opcodes it could
 * emit were the FULL-LINE pair — WOWrInvF for the `nc` hint, ItoMWr for
 * `nc_push`. A strobe with any byte deasserted is what makes the IP emit the
 * PARTIAL pair instead, WOWrInv and WrInv (IP User Guide §2.2.2.1, pp.17-18).
 * That is the whole mechanism: same hint, different strobe, different opcode.
 *
 * The register lives in the reserved tail of the per-port bank, so it takes
 * the SAME two rules as the walker's BASE/BASIS:
 *
 *   1. QUASI-STATIC, LATCHED AT cfg_load. Write the bank, THEN CONFIG/LAUNCH.
 *      A write after CONFIG arms the NEXT task, not the one in flight. (The
 *      strobe cannot ride the command packet: tgen_cmd_t is 348 bit and the
 *      FIFO is 384.)
 *   2. STICKY. It survives soft reset, task completion and process exit, which
 *      is the fifth entry of the sticky-config rule above. tgen_config_t.wstrb
 *      == 0 means FULL LINE and the driver writes the register on EVERY launch
 *      path, so a partial mask left behind by one process cannot turn the next
 *      process's full-line write into a partial one — and cannot do it
 *      silently, which is the failure mode that matters: the task completes,
 *      the op count is right, and only the bytes are wrong.
 *
 * TGEN_PW_ID is the capability gate. On every image built before this the
 * offset decodes to the bank's reserved tail: writes vanish, reads return 0.
 * Read it first — without it a partial-write request on an old bitstream
 * degrades into a full-line write that completes successfully under the wrong
 * opcode name. That is the same trap as TGEN_WALK_ID, with a worse payload,
 * because the row would be filed as WOWrInv when the wire carried WOWrInvF. */
#define TGEN_PW_WSTRB_REG(p)      (TGEN_WALK_BANK(p) + 0xB8u)  /* RW, sticky   */
#define TGEN_PW_WITNESS_REG(p)    (TGEN_WALK_BANK(p) + 0xC0u)  /* RO last W    */
#define TGEN_PW_ID_REG(p)         (TGEN_WALK_BANK(p) + 0xC8u)  /* RO capability*/
#define TGEN_PW_PBEATS_REG(p)     (TGEN_WALK_BANK(p) + 0xD0u)  /* RO [47:0]    */

/* TGEN_PW_ID: [15:0] magic, [23:16] version, [31:24] witness present. */
#define TGEN_PW_ID_MAGIC          0x5057u                 /* "PW" */
#define TGEN_PW_ID_EXPECT         0x0000000001015057ULL
#define TGEN_PW_PBEATS_MASK       0x0000FFFFFFFFFFFFULL   /* 48 bits */

/* The full-line strobe, and the value the RTL resets to. */
#define TGEN_WSTRB_FULL           0xFFFFFFFFFFFFFFFFULL

/* The four masks the design spec's matrix uses, plus the two smoke-only ones.
 * Named here so the actors, the sweeper and the CSV all spell them the same
 * way — mask_id is a frozen CSV column. */
#define TGEN_WSTRB_LO8            0x00000000000000FFULL
#define TGEN_WSTRB_LO32           0x00000000FFFFFFFFULL
#define TGEN_WSTRB_LO63           0x7FFFFFFFFFFFFFFFULL
#define TGEN_WSTRB_HI8            0xFF00000000000000ULL
#define TGEN_WSTRB_ALT32          0x5555555555555555ULL

/* Resolve a tgen_config_t.wstrb (0 = full line) to the value the register
 * takes. Pure; the one place the polarity is decided. */
static inline uint64_t tgen_wstrb_resolve(uint64_t w)
{
    return w ? w : TGEN_WSTRB_FULL;
}

/* popcount of the resolved strobe = bytes this write actually updates. The
 * bandwidth actor divides by this to separate USEFUL bytes from the 64 B a
 * line-equivalent figure would charge. */
static inline unsigned tgen_wstrb_bytes(uint64_t w)
{
    return (unsigned)__builtin_popcountll(tgen_wstrb_resolve(w));
}

/* mask_id <-> strobe, both directions, so the CSV column and the CLI flag
 * cannot drift. Returns 0 / NULL when the name or value is not one of the six.
 * Pure: no MMIO, no handle. */
uint64_t    tgen_wstrb_from_name(const char *name);
const char *tgen_wstrb_name(uint64_t wstrb);


/* TGEN_WALK_CTRL: [0] en, [1] gray, [3:2] run_mode, [8:4] m; rest RAZ/WI. */
#define TGEN_WALK_CTRL_EN_BIT     (1u << 0)
#define TGEN_WALK_CTRL_GRAY_BIT   (1u << 1)
#define TGEN_WALK_CTRL_MODE_SHIFT 2u
#define TGEN_WALK_CTRL_M_SHIFT    4u
#define TGEN_WALK_CTRL_M_MASK     0x1Fu

/* TGEN_WALK_STATUS: [23:0] cnt, [24] en, [25] gray, [27:26] run_mode,
 * [32:28] m. The flags are the ENGINE'S LATCHED view of CTRL, not the CSR
 * bank's, so they say what the task that just ran actually did. */
#define TGEN_WALK_STATUS_CNT_MASK 0xFFFFFFu

/* TGEN_WALK_BASIS_j stores PA[51:6] only; [63:52] and [5:0] are RAZ/WI. That
 * is deliberate: a mask written un-shifted or with junk in the line-offset
 * bits reads back DIFFERENT, which turns a silently-wrong address family into
 * an EIO from tgen_walk_write_bank(). */
#define TGEN_WALK_BASIS_MASK      0x000FFFFFFFFFFFC0ULL

/* TGEN_WALK_ID: [15:0] magic, [23:16] version, [31:24] NBASIS, [39:32] KLO,
 * [47:40] KHI, [55:48] CNT_W. On a bitstream built before the walker, 0x0400
 * decodes to SLAVE_NONE: writes vanish and reads return 0. Nothing else in
 * the bank can tell the host that, so READ THIS FIRST and refuse on mismatch.
 * Without the gate, a walker task on an old image degrades into a plain
 * stride task from TGEN_ADDRESS — which completes, produces plausible
 * traffic, and answers a different question than the one you asked. */
#define TGEN_WALK_ID_MAGIC        0x574Bu               /* "WK" */
#define TGEN_WALK_ID_EXPECT       0x001833061001574BULL

/* The address source's counter is 24 bits wide (TGEN_WALK_CNT_W), so the
 * golden model in plat_walk.h tracks the hardware only for i < 2^24. */
#define TGEN_WALK_CNT_W           24

typedef enum {
    TGEN_WALK_ISSUE       = 0,  /* real AXI requests; the normal FSM          */
    TGEN_WALK_SHADOW_STEP = 1,  /* NO AXI; one address per TGEN_WALK_STEP     */
    TGEN_WALK_SHADOW_FREE = 2,  /* NO AXI; one address per axi_clk cycle      */
    TGEN_WALK_MODE_RSVD   = 3,  /* reserved; refused at launch                */
} tgen_walk_mode_t;

/* The walker half of a task's config. Carried BY VALUE inside tgen_config_t,
 * so a zero-initialised config disarms the walker — see the sticky rule. */
typedef struct {
    int              en;      /* 0 = this task does not walk (the default)  */
    int              gray;    /* 1 = Gray order (one mask flipped per step) */
    tgen_walk_mode_t mode;
    int              m;       /* basis masks in use, 0..TGEN_WALK_NBASIS    */
    uint64_t         base;    /* a0; must be 64 B aligned                   */
    uint64_t         basis[TGEN_WALK_NBASIS];  /* K_j, PA[51:6] only        */
} tgen_walk_cfg_t;

/* TGEN_WALK_STATUS plus the two readback registers, as one snapshot. */
typedef struct {
    uint32_t cnt;              /* addresses consumed since the last start   */
    int      en, gray, mode, m;/* the engine's LATCHED view of CTRL         */
    uint64_t addr_rb;          /* addr(cnt - 1); 0 before the first one     */
    uint64_t acc;              /* rotl1-XOR digest over every consumed addr */
} tgen_walk_rb_t;

/* ---- Task configuration ------------------------------------------------- */

typedef struct {
    uint64_t address;        /* byte address of the first request         */
    uint64_t pattern;        /* 64-bit seed; replicated ×8 → 512-bit wdata*/
    uint64_t pattern_delta;  /* added to pattern after each write request */
    uint32_t times;          /* number of requests to issue (>= 1)        */
    uint32_t stride;         /* address increment per request in bytes     */
    uint8_t  cache_hint;     /* bits [3:0]; forwarded as AXI user bits    */
    uint8_t  read_hint;      /* bits [3:0] of read hint; only consulted    *
                              * when do_followup_rd is set                  */
    int      is_write;       /* 0 = read task, 1 = write task             */
    int      do_followup_rd; /* 1 = write-read mode: after the write phase,*
                              * issue a single read at @address timed end-  *
                              * to-end. Requires is_write=1 and times==1;   *
                              * otherwise silently treated as plain write.  */
    int      skip_reset;     /* 1 = skip step 0 soft_reset; preserves     *
                              * current_id across tasks. Caller must       *
                              * guarantee the FSM is already in IDLE.      */
    int      target_hdm;     /* 1 = address is in the device's HDM range; *
                              * sets a{r,w}user[5]. Required by IP user    *
                              * guide §2.2.2.4 for HDM PAs. Must be 0 for  *
                              * host-attached DRAM. Same value is used for *
                              * the follow-up read phase (same PA).         */
    int      d2h_bypass;     /* 1 = device bias: sets a{r,w}user[4] so the *
                              * device resolves coherence locally instead   *
                              * of asking the host. HDM PAs ONLY, and the   *
                              * RTL does not check that — read the bit-7    *
                              * note above, including the MANDATORY         *
                              * post-run tgen_ext_flush_dev(). 0 = host     *
                              * bias, which is what every caller that omits *
                              * this field gets.                            */
    uint32_t pressure_ops;   /* TGEN_MODE_PRESSURE only: 0 = manual (wrap  *
                              * the active set until STOP_BOTH), >0 = stop  *
                              * after that many ops. The hardware ignores   *
                              * it when MODE[3]=0, but the driver still     *
                              * writes it on every launch so a sticky value *
                              * cannot leak — see the sticky rule above.    */
    double   mops;           /* per-engine offered-load cap for THIS task; *
                              * 0 = unpaced, which is what every caller     *
                              * that omits the field gets. Written to       *
                              * TGEN_RATE on every launch for the same      *
                              * sticky-register reason as pressure_ops: the *
                              * register is not cleared by any reset, and a  *
                              * cap left behind by someone else's paced run  *
                              * would otherwise throttle this task silently. */
    uint64_t wstrb;          /* AXI byte strobe for the WRITE beats of this  *
                              * task. 0 (the zero-initialised default, and    *
                              * what every caller written before partial      *
                              * writes existed gets) means FULL LINE — the    *
                              * driver resolves it to all-ones and the task   *
                              * is byte-for-byte the historical one.          *
                              *                                               *
                              * Any other value makes the IP emit the PARTIAL *
                              * opcode for this task's hint: `nc` becomes     *
                              * WOWrInv instead of WOWrInvF, `nc_push`        *
                              * becomes WrInv instead of ItoMWr. It is        *
                              * therefore NOT a payload knob — it changes     *
                              * which protocol flow runs, and WrInv does not  *
                              * have ItoMWr's host-cache push semantics.      *
                              *                                               *
                              * Needs a bitstream with TGEN_PW_ID; the launch *
                              * path refuses a non-zero value otherwise       *
                              * rather than issue a full-line write under a   *
                              * partial-write row name. 0 is refused by the   *
                              * RTL on a write task (an empty strobe updates  *
                              * nothing) — which is unreachable from here,    *
                              * since 0 means full line.                      */
    tgen_walk_cfg_t walk;    /* The walker bank for the port this task arms. *
                              * en = 0 (the zero-initialised default) means  *
                              * "plain stride task", and the launch path     *
                              * still writes TGEN_WALK_CTRL = 0 for it — the *
                              * fourth entry of the sticky-config rule. When *
                              * en = 1 the engine ignores address/stride for *
                              * address generation and walks                 *
                              * base + span{basis[0..m-1]} instead; keep     *
                              * .address == .walk.base anyway so             *
                              * TGEN_DBG_CURR_ADDR and the trace readers     *
                              * cannot disagree with the run.                */
} tgen_config_t;

/**
 * tgen_pack_hint_reg - Pack a task config into the 12-bit TGEN_CACHE_HINT
 * register value.
 *
 * Pure: no MMIO, no handle, no state, so tests/unit can pin the packing with
 * no hardware.
 *
 * IT EXISTS BECAUSE THE PACKING USED TO BE AN INLINE EXPRESSION DUPLICATED IN
 * TWO PLACES — the single-port launch path and the two-port config writer.
 * They were a mirror pair with no compile error on divergence, and that is
 * exactly how bit 7 came to have no path to the register at all: the RTL grew
 * d2h_bypass, both copies kept masking the caller's hint with 0xF, and a
 * "device bias" task would have run silently in host bias. One packer, two
 * callers.
 */
uint64_t tgen_pack_hint_reg(const tgen_config_t *cfg);

/* ---- Handle ------------------------------------------------------------- */

typedef struct {
    struct avmm_mem mem;     /* mmap'd BAR2 handle (from avmm.h)          */
    char            bdf[64]; /* cached BDF for forensic config-space dumps */

    /* Manual-pressure session bookkeeping. DRIVER-PRIVATE — do not read or
     * write it from a caller; tgen_open() zeroes it.
     *
     * It exists because manual pressure is the ONE operation in this API that
     * outlives the call that started it: the hardware keeps issuing until
     * someone stops it. Two things then need remembering across calls — that a
     * session is open (so a second start cannot orphan the first) and when it
     * started (so the stop path can enforce the 32-bit-wrap ceiling, see
     * TGEN_PRESSURE_MAX_MS). Kept on the handle rather than in a file-static so
     * that the state cannot be shared by two handles that are not the same
     * device, and so a caller that never opened a handle has no session at
     * all. */
    int             pressure_active;  /* 1 between _start() and _stop()     */
    uint64_t        pressure_t0_ms;   /* CLOCK_MONOTONIC ms at the launch   */
    uint32_t        pressure_max_ms;  /* THIS run's declared ceiling, taken
                                       * from tgen_pressure_cfg_t.max_ms and
                                       * already refused up front if it was
                                       * above TGEN_PRESSURE_MAX_MS         */
} tgen_handle_t;


/* ---- Walker API (fpga_spec §4.13, doc/tgen_walker_host_guide.md) ---------
 *
 * The pure half is pinned by tests/unit/tgen_abi_test.c; it is a MIRROR of
 * what traffic_generator_pkg.sv decides, and a mirror that drifts does not
 * fail — it lies.
 */

/* Pack a walker config into the TGEN_WALK_CTRL word. Returns 0 for a config
 * with en == 0, which is what disarms the bank. Pure. */
uint64_t tgen_walk_pack_ctrl(const tgen_walk_cfg_t *w);

/* Decode TGEN_WALK_ID. Returns 0 when the magic matches (the fields are then
 * written to the non-NULL out params), -1 otherwise. Pure. */
int tgen_walk_unpack_id(uint64_t id, int *version, int *nbasis,
                        int *klo, int *khi);

/* Decode TGEN_WALK_STATUS into the cnt/flag half of @rb. Leaves addr_rb and
 * acc alone — tgen_walk_readback() fills those. Pure. */
void tgen_walk_unpack_status(uint64_t st, tgen_walk_rb_t *rb);

/**
 * tgen_walk_validate - Host mirror of the RTL's walker launch guard.
 *
 * @cfg:     the task about to be launched
 * @mode:    the TGEN_MODE word this task will run under. It is a separate
 *           sticky register, not a field of @cfg, and two of the guard rows
 *           depend on it — hence the explicit parameter, exactly as in
 *           tgen_pressure_validate(). Pass the value you are about to
 *           program, or the one you read back.
 * @why:     receives a one-sentence reason on refusal (may be NULL)
 *
 * Returns 0 when the launch is legal, non-zero when the RTL would answer
 * TGEN_STATUS_REFUSED. Pure: no MMIO, no handle. It exists so a caller gets a
 * sentence instead of a status code; keep it in sync with fpga_spec §4.13.7,
 * because a divergence shows up as a TGEN_STATUS_REFUSED that the host said
 * was fine. Returns 0 for every walk.en == 0 config, so the legacy ABI cannot
 * see it. */
int tgen_walk_validate(const tgen_config_t *cfg, uint32_t mode,
                       char *why, size_t why_len);

/**
 * tgen_walk_probe - Read TGEN_WALK_ID and refuse a bitstream without a walker.
 *
 * @id: receives the raw register value even on failure (may be NULL), so a
 *      caller can print the 0 that says "old bitstream".
 *
 * Returns 0 when the magic matches; -1 with errno == ENODEV when it does not.
 * CALL THIS BEFORE ANY OTHER WALKER MMIO. */
int tgen_walk_probe(tgen_handle_t *h, uint64_t *id);

/**
 * tgen_walk_readback - Snapshot STATUS + ADDR_RB + ACC for one port.
 *
 * ONLY WHILE THE PORT IS QUIESCENT. The three registers cross from axi_clk to
 * the CSR domain unsynchronized and are quasi-static by protocol; a read
 * during an ISSUE run returns a torn value — not an approximation, a value
 * that never existed. The valid window is any time between completion (ACK
 * included) and the next START: `start` clears the trio, task completion does
 * not. Pair cnt against tgen_batch_result_t.p*.req_counter / TGEN_DBG_COUNTERS,
 * which are the same completion snapshot.
 */
int tgen_walk_readback(tgen_handle_t *h, int port, tgen_walk_rb_t *rb);

/**
 * tgen_walk_step - Advance a SHADOW_STEP run by one address.
 *
 * @expect_cnt: the cnt value that proves the step landed, i.e. k + 1 for the
 *              k-th address (0-based)
 * @addr:       receives TGEN_WALK_ADDR_RB == addr(k)
 *
 * TGEN_WALK_STEP IS A PULSE, NOT A QUEUE. A step that arrives while the
 * engine is not in EXEC_REQ — task finished, or never started — is dropped.
 * So the protocol is "write, then poll cnt until it reaches k+1", never
 * "write N times and read once". Seeking is just stepping: address i is what
 * you see after i+1 steps.
 *
 * The launch that arms a SHADOW_STEP task must be NON-BLOCKING
 * (tgen_dual_launch(), not tgen_run()): the task does not complete until the
 * host has stepped it, so a blocking launch deadlocks until its timeout.
 *
 * Returns 0, or -1 with errno == ETIMEDOUT when cnt never reached @expect_cnt.
 */
int tgen_walk_step(tgen_handle_t *h, int port, uint32_t expect_cnt,
                   uint64_t *addr, uint32_t timeout_us);

/**
 * tgen_walk_disarm - Clear TGEN_WALK_CTRL on BOTH banks.
 *
 * The walker half of tgen_pressure_disarm(): call it on every exit path, and
 * make it the first rung of a smoke test's recovery ladder. A leaked
 * walk_en = 1 does not break the run that leaked it — it turns the NEXT
 * process's plain stride task into a walk of a stale address family, with no
 * error and no counter that disagrees.
 */
int tgen_walk_disarm(tgen_handle_t *h);

/* ---- Partial-write API (ds 2026-09-10 §3.1, §5.1) ------------------------ */

/**
 * tgen_pw_probe - Read TGEN_PW_ID and refuse a bitstream without partial-write
 * support.
 *
 * READ THIS BEFORE ARMING ANY MASK. On an image built before the strobe bank
 * the offset is the walker bank's reserved tail: writes are dropped and reads
 * return 0. Nothing else in the bank can tell the host that, and the failure is
 * silent in the worst possible way — the task runs, succeeds, and emits the
 * FULL-LINE opcode under a row labelled with the partial one.
 *
 * @id, when non-NULL, gets the raw register whether or not the check passes,
 * so a caller can put it in a manifest.
 *
 * Returns 0 when the magic and version match, -1 with errno == ENODEV
 * otherwise.
 */
int tgen_pw_probe(tgen_handle_t *h, uint64_t *id);

/**
 * tgen_pw_supported - the same question, SILENTLY.
 *
 * tgen_pw_probe() prints a paragraph, because it is the gate in front of a run
 * that would otherwise produce full-line numbers under a partial-write name.
 * A caller that is merely deciding whether a witness exists — a full-line
 * control, a status dump — must not print that paragraph, or a legitimate
 * control run looks like a failure.
 *
 * Returns 1 when the image has the strobe bank, 0 when it does not or the read
 * failed. Never prints.
 */
int tgen_pw_supported(tgen_handle_t *h);

/**
 * tgen_pw_readback - The W-handshake witness for one port.
 *
 * @witness is the strobe on that port's last NON-BARRIER W beat — what the
 * wire carried, not what the host asked for. @pbeats is a free-running count
 * of W beats whose strobe was not all-ones; it survives task boundaries and
 * soft reset, so only a DIFFERENCE across a window is a measurement.
 *
 * Both cross from the AXI clock domain without a shutter. Valid by protocol
 * ONLY while the port is quiescent — same rule as tgen_walk_readback().
 * Reading them mid-stream returns a torn value.
 */
int tgen_pw_readback(tgen_handle_t *h, int port, uint64_t *witness,
                     uint64_t *pbeats);

/**
 * tgen_pw_disarm - Restore BOTH banks to the full-line strobe.
 *
 * The partial-write half of tgen_pressure_disarm(): call it on every exit
 * path. See the fifth entry of the sticky-config rule for what a leaked mask
 * does to the next process.
 */
int tgen_pw_disarm(tgen_handle_t *h);

/* ---- Global outstanding-window API (device_admission ds 2026-09-08 §2) ----
 *
 * ALL THREE ARE CAPABILITY-GATED. On a bitstream without the limiter the
 * three registers decode inside SLAVE_TGEN but hit no case, so writes vanish
 * and reads return 0. tgen_window_probe() is the only thing that tells the two
 * apart, and tgen_window_set() calls it for every non-zero N: a silently
 * dropped cap would turn an "N = 4" cell into an unbounded one that still
 * completes, reports SUCCESS, and lands in the CSV as a window measurement.
 */

/* Read TGEN_WINDOW_CAP. Returns 0 when the magic matches (@cap, @version and
 * @nwidth are then filled if non-NULL), -1 with errno = ENODEV otherwise.
 * Quiet: the caller decides whether an absent limiter is fatal. */
int tgen_window_probe(tgen_handle_t *h, uint64_t *cap, int *version,
                      int *nwidth);

/* Program the global cap. @n == 0 restores the legacy open-loop behaviour and
 * is accepted on EVERY bitstream, capability or not — that is what keeps every
 * pre-limiter caller working unchanged. @n > 0 requires the capability and a
 * DRAINED generator (STATUS says O == R == 0); changing N with requests in
 * flight is refused, not silently applied, because the credit pool would then
 * be inconsistent with the live count. Returns 0, or -1 with errno set
 * (ENODEV = no limiter, EBUSY = not drained, ERANGE = n > TGEN_WINDOW_N_MAX). */
int tgen_window_set(tgen_handle_t *h, uint32_t n);

/* Read TGEN_WINDOW_STATUS. Any out param may be NULL. Returns 0 on a register
 * read, -1 on I/O error; a bitstream without the limiter reads all zeros,
 * which is why this is NOT a substitute for tgen_window_probe(). */
int tgen_window_status(tgen_handle_t *h, uint32_t *outstanding,
                       uint32_t *reserved, uint32_t *interval_max,
                       int *underflow);

/* ---- API ---------------------------------------------------------------- */

/**
 * tgen_open - Open and mmap BAR2 for the traffic generator.
 *
 * @h:   caller-allocated handle to initialise
 * @bdf: PCI BDF string, e.g. "0000:bd:00.1"
 *
 * Returns 0 on success, -1 (with errno set) on failure.
 */
int tgen_open(tgen_handle_t *h, const char *bdf);

/**
 * tgen_close - Unmap and close the BAR handle.
 * Safe to call on a partially-initialised handle.
 */
void tgen_close(tgen_handle_t *h);

/**
 * tgen_reset - Assert soft reset and drain in-flight AXI responses.
 *
 * Writes 1 to TGEN_SOFT_RESET, then polls TGEN_DBG_AXI_CHAN until both
 * bvalid (bit 5) and rvalid (bit 35) are clear. Config registers are
 * preserved — including TGEN_MODE and TGEN_PRESSURE_OPS, so this is NOT a
 * way to disarm a leftover TGEN_MODE_PRESSURE. Call this before launching a
 * new task to recover from any stuck state.
 *
 * Returns 0 on success, -1 on register I/O error.
 */
int tgen_reset(tgen_handle_t *h);

/**
 * tgen_set_mode - Program TGEN_MODE_REG with the given issue-mode bits.
 *
 * @mode: bitwise OR of TGEN_MODE_* constants. 0 restores the default
 *        parallel, no-fence behavior. Sticky like the other cfg regs:
 *        each subsequent tgen_run() inherits whatever was last written
 *        until cleared. SOFT_RESET preserves the mode bits.
 *
 * Returns 0 on success, -1 on register I/O error.
 */
int tgen_set_mode(tgen_handle_t *h, uint32_t mode);

/**
 * tgen_set_rate_mops - Program TGEN_RATE_REG from a rate in Mops/s.
 *
 * @mops: PER-ENGINE offered-load cap. 0 disables pacing. Values above
 *        TGEN_RATE_MAX_MOPS (400) are clamped by the RTL, so an aggregate
 *        above 400 must be split across the two ports, not requested here.
 *
 * Sticky like the other cfg regs, and it is part of the CONFIG payload — so
 * the two ports can carry different caps within one batch.
 *
 * PREFER tgen_config_t.mops. Every launch path writes TGEN_RATE from that
 * field, so a task that says nothing about pacing is explicitly unpaced rather
 * than inheriting whatever the last run left behind (see the sticky-config
 * rule above). This entry point stays for the one caller that has to program
 * the register outside a task — a recovery path pinning it back to 0.
 *
 * THE CAP IS AN UPPER BOUND, NOT A MEASUREMENT. Always read the achieved rate
 * back from the batch stats; a row where achieved sits well below the cap is
 * itself the finding.
 *
 * Returns 0 on success, -1 on register I/O error.
 */
int tgen_set_rate_mops(tgen_handle_t *h, double mops);

/**
 * tgen_cmd - Enqueue one command kind with the current config registers as
 * its payload (fpga_spec §4.11).
 *
 * CONFIG_P1 / CONFIG_P0 produce no completion, so they do not need — and must
 * not be given — a TGEN_LAST_TASK_DONE poll. START_BOTH / STOP_BOTH /
 * RESET_BOTH do complete; use tgen_wait_batch() for those.
 *
 * Returns 0 on success, -1 on register I/O error.
 */
int tgen_cmd(tgen_handle_t *h, tgen_cmd_kind_t kind);

/**
 * tgen_check_ready - Poll TGEN_DEVICE_READY until the FSM is idle.
 *
 * Blocks until bit 0 of TGEN_DEVICE_READY reads 1.
 *
 * Returns 0 on success, -1 on register I/O error.
 */
int tgen_check_ready(tgen_handle_t *h);

/**
 * tgen_cxl_reset - Initiate a CXL Reset against the IP itself.
 *
 * Per the R-Tile CXL IP User Guide §2.X (table "PCIe DVSEC for CXL Device
 * Register Field Mapping into CXL IP", cafu2ip_csr0_cfg_if bit 34) and the
 * notes around CXL 2.0 §9.7: this IP does NOT implement PCIe FLR; instead,
 * software triggers a CXL Reset by writing the **Initiate CXL Reset** bit
 * in DVSEC CXL Control 2 (bit 2 of the 16-bit register at DVSEC + 0x0E).
 * For the Type 2 variant the CXL Reset flushes all caches in the device,
 * which is the host-side equivalent of an IP soft-reset and is the
 * recommended recovery path when the IP's write pipeline wedges.
 *
 * Operation (offsets per cafu_csr0_cfg_pkg.sv —
 * DVSEC_FBCTRL2_STATUS2_CR_ADDR = 12'hF10, packed as
 * {Status2[31:16], Control2[15:0]} within a single 32-bit dword):
 *   1. Derive PF0 BDF from h->bdf (last char '.N' -> '.0').
 *   2. Open PF0 config space (writable).
 *   3. Walk extended caps to find DVSEC with vendor=0x1e98 ID=0x0000
 *      (PCIe DVSEC for CXL Devices). Skip if not found.
 *   4. Read dword at DVSEC+0x10, set bit 2 of the lower 16 bits
 *      (CXL Control 2 . Initiate CXL Reset), write back.
 *   5. Poll the same dword's upper 16 bits (CXL Status 2) until
 *      bit 1 (Reset Complete) or bit 2 (Reset Error) is asserted,
 *      capped at @timeout_ms.
 *   6. Clear Control 2 bit 2 so we don't re-trigger on next access.
 *
 * Requires that the CAFU/application logic implements DVSEC Control 2
 * (the Intel reference design does). The forensic dump shows a zero
 * Control 2 / nonzero Status 2 on a healthy device, confirming the
 * register is present in your build.
 *
 * Returns:
 *    0 on Reset Complete,
 *   -1 on Reset Error reported by IP,
 *   -2 on timeout (neither Complete nor Error within @timeout_ms),
 *   -3 on plumbing failure (PF0 derivation, config open, DVSEC missing).
 */
int tgen_cxl_reset(tgen_handle_t *h, uint32_t timeout_ms);

/**
 * tgen_pci_reset - Best-effort host-only recovery via Linux PCI sysfs.
 *
 * Two-stage strategy, both done without any CAFU-side cooperation:
 *
 *   1. Try `/sys/bus/pci/devices/<BDF>/reset`. Under the hood the kernel
 *      picks FLR / AF-FLR / PM reset / bridge SBR based on what's
 *      advertised. Note: this file is omitted entirely when the kernel
 *      determined no reset method is usable (e.g. on this R-Tile design,
 *      FLR is not implemented per the IP user guide, and the CXL device
 *      sits on a root complex with no upstream bridge to drive SBR
 *      through — so this path will typically ENOENT here).
 *
 *   2. Fall back to `remove` + bus `rescan`. This does NOT reset the IP's
 *      internal state — DCOH / CXL.cache pipeline state survives — but it
 *      forces full kernel re-enumeration: driver unbind, PCI resources
 *      freed, BARs re-programmed on re-discovery. Useful when stale
 *      kernel-side state is the obstacle. If the IP itself is wedged
 *      (write pipeline stuck per Intel known issue), only a power cycle
 *      or the CXL Reset DVSEC path (see tgen_cxl_reset) clears it.
 *
 * Tears down h->mem and re-mmaps BAR2 after the reset/rescan.
 *
 * @h:   open handle; on success h->mem is re-mmapped on the same BDF.
 * @pf0: if non-zero, target PF0 (sibling function .0) for the reset/
 *       remove. PF0 is where the CXL link / DVSECs / AER live, so
 *       acting on PF0 also disturbs PF1 in most topologies. Pass 1
 *       unless you have a specific reason to target only the driven
 *       function.
 *
 * Returns:
 *    0 on reset path completed and BAR re-mapped,
 *   -1 if both /sys reset and the remove/rescan path failed (errno set),
 *   -2 if reset/rescan completed but BAR2 reopen failed afterwards.
 */
int tgen_pci_reset(tgen_handle_t *h, int pf0);

/**
 * tgen_pcie_reset - Standard PCIe-protocol reset via raw config space.
 *
 * Sits between tgen_cxl_reset (proprietary Intel CXL DVSEC reset) and
 * tgen_pci_reset (Linux sysfs reset / remove+rescan): this one pokes
 * config space directly using only PCIe-spec mechanisms, useful when
 * (a) the kernel refused to expose /sys/.../reset, (b) you want a
 * specific PCIe mechanism rather than letting the kernel pick, or
 * (c) you're recovering on a non-Intel CXL device with no DVSEC reset.
 *
 * Tries, in order:
 *
 *   1. PCIe Function Level Reset (FLR) — issued by writing
 *      DevCtl[15] = 1 in the PCIe Express Capability. Only attempted
 *      if DevCap[28] (FLR Capability) is advertised. After the write,
 *      polls DevSta[5] (TransactionPending) to detect completion,
 *      then continues to the post-reset config restore. Spec window
 *      is "<=100ms" but real devices can take up to 1s.
 *
 *   2. PCI Power Management Reset (D3hot→D0) — set PowerState to D3hot
 *      (PMCSR[1:0]=11) in the PM Capability, wait T_d3hot (10ms min),
 *      set it back to D0. Only attempted if PMC[3] (NoSoftRst) is
 *      CLEAR, meaning the device advertises that a PM transition
 *      causes a soft reset. (R-Tile CXL endpoints set NoSoftRst=1,
 *      so PM Reset is a no-op on those — the function will report
 *      "no usable method" and return -1.)
 *
 * BARs and the COMMAND register are reset by FLR per spec, and may be
 * reset by PM Reset depending on device behavior, so this function
 * saves the BAR/COMMAND/CacheLineSize/Latency registers before the
 * reset and re-writes them afterwards (BARs first, COMMAND last so
 * MSE/BME aren't asserted until decoding is set up). h->mem is closed
 * before the reset and re-mmapped after.
 *
 * @h:          open handle; h->mem is closed+reopened on success.
 * @timeout_ms: max wait for the chosen reset path to complete.
 *
 * Returns:
 *    0 on success — one of FLR or PM Reset completed and BAR reopened,
 *   -1 if the device advertises neither FLR nor PM Reset (caller should
 *      fall through to tgen_cxl_reset or tgen_pci_reset),
 *   -2 if reset completed but BAR2 reopen afterwards failed,
 *   -3 on plumbing failure (config-space open, capability walk, etc.).
 */
int tgen_pcie_reset(tgen_handle_t *h, uint32_t timeout_ms);

/**
 * tgen_run - Configure and launch one task; block until completion.
 *
 * Sequence:
 *   0. Soft-reset FSM and drain AXI.
 *   1. Poll TGEN_DEVICE_READY until 1.
 *   2. Write all config registers.
 *   3. Write TGEN_DATA_FRAME_VALID = 1.
 *   4. Poll TGEN_LAST_TASK_DONE until non-zero.
 *   5. Copy status into *out.
 *   6. Write TGEN_TASK_DONE_ACK = 1.
 *
 * @h:   open handle
 * @cfg: task configuration
 * @out: receives the 3-bit completion status (may be NULL)
 *
 * Returns  0 on TGEN_STATUS_SUCCESS.
 * Returns -1 on register I/O error or if hardware reports an error status.
 */
int tgen_run(tgen_handle_t *h, const tgen_config_t *cfg, tgen_status_t *out);

/**
 * tgen_run_timed - Same as tgen_run, but also returns the FPGA-side cycle
 * count from TGEN_LAST_TASK_DONE[63:32]. @out_cycles may be NULL to discard.
 *
 * The cycle count is in the PLD-clock domain; convert with
 * tgen_cycles_to_ns(). On overflow (>32 b of cycles, ~10.7 s at 400 MHz)
 * the cycles field saturates and is unreliable — tgen_run_timed returns
 * the cycles unchanged but logs a warning to stderr.
 */
int tgen_run_timed(tgen_handle_t *h, const tgen_config_t *cfg,
                   tgen_status_t *out, uint32_t *out_cycles);

/* Split the same single-port path at the launch boundary. Prepare performs
 * reset/ready/config/walker programming but issues NO task. The caller may
 * bracket run_prepared_timed with host counters. Do not issue another TGEN
 * command or change its config between these calls. MODE is caller-owned,
 * exactly as for tgen_run_timed. Completion polling and ACK are unchanged. */
int tgen_prepare(tgen_handle_t *h, const tgen_config_t *cfg);
int tgen_run_prepared_timed(tgen_handle_t *h, tgen_status_t *out,
                            uint32_t *out_cycles);
/* Quiescent legacy-port completion counters; retained after ACK, replaced by
 * the next completed task. Read outside a host measurement window. */
int tgen_task_counts(tgen_handle_t *h, uint32_t *issued, uint32_t *responses);

/**
 * tgen_run_write - Convenience wrapper for a write task.
 * @target_hdm: 0 = host-attached, 1 = HDM. See doc/hdm_wedge_issue.md.
 */
int tgen_run_write(tgen_handle_t *h,
                   uint64_t addr, uint64_t pat, uint64_t dpat,
                   uint32_t times, uint32_t stride, uint8_t hint4,
                   int target_hdm, tgen_status_t *out);

/**
 * tgen_run_read - Convenience wrapper for a read task.
 * @target_hdm: 0 = host-attached, 1 = HDM. See doc/hdm_wedge_issue.md.
 */
int tgen_run_read(tgen_handle_t *h,
                  uint64_t addr, uint32_t times, uint32_t stride,
                  uint8_t hint4, int target_hdm, tgen_status_t *out);

/**
 * tgen_run_read_timed - Read with FPGA-side cycle count returned via
 * @out_cycles.  Issues exactly one 64-byte read at @addr (times=1).
 */
int tgen_run_read_timed(tgen_handle_t *h, uint64_t addr, uint8_t hint4,
                        int target_hdm,
                        tgen_status_t *out, uint32_t *out_cycles);

/**
 * tgen_run_write_fence_timed - One-shot write-fence: issues a single 64-byte
 * write at @addr with @wr_hint, then a Write-Barrier ext-op, and returns the
 * FPGA-measured cycle count for the pair via @out_cycles.
 *
 * This supersedes the old write-read probe. A plain write's B-response fires
 * as soon as the DCOH *commits* the write — the line may still be draining to
 * memory or pending a snoop. The trailing Write-Barrier stalls the AW pipeline
 * until the prior write actually completes, so the timer reflects when the
 * write is ordered/visible, without issuing a read (which would itself change
 * the line's cache state and so distort the very transition being measured).
 *
 * MEASURED 2026-09-03 (log/wowrinvf_breakdown/v1_20260903, TGEN trace frame):
 * for host-memory WOWrInvF, ItoMWr and RdOwnNoData the plain write's B already
 * comes after the host's last message (ExtCmp / GO_WritePull + data sent /
 * GO-E + install). The barrier then waits for nothing: fenced minus the
 * write's own AW->B is 26-37 ns on 20 of 21 corners, and an idle barrier's
 * AW->B is 27.5 ns (11 PLD cycles). So a write-fence number = the plain-B
 * number + ~30 ns of instrument constant, for all three opcodes; the
 * "commit before drain" caveat above was not observed on these paths.
 */
int tgen_run_write_fence_timed(tgen_handle_t *h, uint64_t addr, uint64_t pat,
                               uint8_t wr_hint, int target_hdm,
                               tgen_status_t *out, uint32_t *out_cycles);

/**
 * tgen_run_read_batch_timed - Serialized batch read. Issues @n single-beat
 * 64-byte reads (hint @hint4) starting at @addr, stride @stride, under
 * TGEN_MODE_SERIALIZE (at most one outstanding), as ONE traffic-generator
 * task. @out_cycles is the total FPGA cycle count for all @n reads — divide
 * by @n for per-op latency. The mode is restored to 0 on return.
 *
 * Because the engine serializes, cycles(n) ~= n * cycles(1), so per-op latency
 * matches the single-op path while paying only ONE host MMIO round-trip for
 * the whole batch (vs @n round-trips).
 */
int tgen_run_read_batch_timed(tgen_handle_t *h, uint64_t addr, uint32_t n,
                              uint32_t stride, uint8_t hint4, int target_hdm,
                              tgen_status_t *out, uint32_t *out_cycles);

/**
 * tgen_run_write_fence_batch_timed - Serialized+fenced batch write. Issues @n
 * 64-byte writes (hint @hint4, pattern @pat += @dpat) starting at @addr, stride
 * @stride, under TGEN_MODE_SERIALIZE|TGEN_MODE_FENCE_WRITES — each write is
 * followed by a Write-Barrier (a fence between every consecutive pair; none
 * after the last), as ONE task. This is the batched form of the per-op
 * write-fence measurement. @out_cycles is the total for the @n writes plus the
 * @n-1 barriers; per-op = total/@n. The mode is restored to 0 on return.
 */
int tgen_run_write_fence_batch_timed(tgen_handle_t *h, uint64_t addr,
                                     uint64_t pat, uint64_t dpat, uint32_t n,
                                     uint32_t stride, uint8_t hint4,
                                     int target_hdm,
                                     tgen_status_t *out, uint32_t *out_cycles);

/* ---- The same two, with an explicit byte strobe -------------------------
 *
 * @wstrb == 0 means FULL LINE, so tgen_run_write_fence_batch_timed(...) is
 * exactly tgen_run_write_fence_batch_timed_wstrb(..., 0) — the two-argument
 * forms above are thin wrappers, not a second implementation.
 *
 * THE STROBE APPLIES TO THE MEASURED WRITES ONLY. The trailing Write-Barrier
 * that tgen_run_write_fence_timed_wstrb() issues is its own task with its own
 * config and stays full-line: it is an extended op, not a data write. The same
 * rule binds every caller — the design spec makes it a hard gate, because a
 * seed or a state construction that inherited the mask would leave the line's
 * unselected bytes holding something no one intended and the byte-correctness
 * check would then be checking the wrong thing.
 *
 * PLAIN vs FENCED are different measurements, not one with an offset: the
 * fenced number carries the barrier's own AW->B. Do not subtract a full-line
 * barrier constant from a partial-write fenced number. */
int tgen_run_write_fence_timed_wstrb(tgen_handle_t *h, uint64_t addr,
                                     uint64_t pat, uint8_t wr_hint,
                                     int target_hdm, uint64_t wstrb,
                                     tgen_status_t *out, uint32_t *out_cycles);

int tgen_run_write_fence_batch_timed_wstrb(tgen_handle_t *h, uint64_t addr,
                                           uint64_t pat, uint64_t dpat,
                                           uint32_t n, uint32_t stride,
                                           uint8_t hint4, int target_hdm,
                                           uint64_t wstrb, tgen_status_t *out,
                                           uint32_t *out_cycles);

/**
 * tgen_run_write_batch_timed_wstrb - Serialized batch write with NO barrier.
 *
 * The PLAIN half of the two timing modes: @n writes under TGEN_MODE_SERIALIZE
 * alone, at most one outstanding, no Write-Barrier between them. @out_cycles
 * is the total for the @n writes; per-op = total/@n.
 *
 * What it costs you relative to the fenced form: the B response fires when the
 * DCOH commits the write, which on the host-memory full-line paths measured
 * 2026-09-03 was already after the host's last message — but that was measured
 * for WOWrInvF / ItoMWr / RdOwnNoData, and WOWrInv / WrInv have a different
 * completion protocol. Report the two modes separately and let the difference
 * be the evidence.
 */
int tgen_run_write_batch_timed_wstrb(tgen_handle_t *h, uint64_t addr,
                                     uint64_t pat, uint64_t dpat, uint32_t n,
                                     uint32_t stride, uint8_t hint4,
                                     int target_hdm, uint64_t wstrb,
                                     tgen_status_t *out, uint32_t *out_cycles);

/* ---- Two-port batches (fpga_spec §4.11) ---------------------------------- */

/**
 * tgen_port_result_t - one engine's completion record.
 * A port that was not armed for the batch reports TGEN_STATUS_INVALID.
 */
typedef struct {
    tgen_status_t status;
    uint32_t      cycles;       /* PLD-clock cycles; see tgen_cycles_to_ns  */
    int           cycles_ovfl;
    uint32_t      req_counter;  /* ops issued                               */
    uint32_t      resp_counter; /* ops completed                            */
    uint64_t      curr_addr;    /* allocation cursor at completion          */
} tgen_port_result_t;

typedef struct {
    tgen_status_t      agg;     /* aggregate: error > refused > stopped > ok */
    tgen_port_result_t p1;
    tgen_port_result_t p0;
} tgen_batch_result_t;

/* The default completion deadline, in ms. Sized for a task that a caller did
 * not budget: single-op and small-batch work completes in microseconds, so
 * anything past this is a wedge rather than a slow batch. A caller whose task
 * has a KNOWN duration (a finite pressure budget, say) must not inherit this
 * number — it would abort a healthy run and point the operator at the reset
 * ladder. Use tgen_wait_batch_timeout() with a deadline derived from the
 * budget instead. */
#define TGEN_BATCH_WAIT_MS   5000u

/**
 * tgen_wait_batch_timeout - Poll TGEN_LAST_TASK_DONE for a batch completion,
 * read both ports' records, and ACK.
 *
 * @out:        receives the aggregate plus both per-port records (may be NULL).
 * @timeout_ms: abort after this much wall time with no completion. Measured in
 *              MILLISECONDS from the first poll — not as a difference of whole
 *              seconds, which used to make the nominal "5 s" abort fire
 *              anywhere between 4.0 s and 5.0 s and left a documented op
 *              budget that could never be waited out.
 *
 * Returns 0 when the aggregate is SUCCESS, -1 otherwise (including I/O error
 * and timeout). A graceful STOP reports TGEN_STATUS_STOPPED and returns -1,
 * which is correct for "did the batch run to completion" — check @out->agg if
 * a stop is the expected outcome.
 */
int tgen_wait_batch_timeout(tgen_handle_t *h, tgen_batch_result_t *out,
                            uint32_t timeout_ms);

/**
 * tgen_wait_batch - tgen_wait_batch_timeout() with the TGEN_BATCH_WAIT_MS
 * default. Same contract in every other respect.
 */
int tgen_wait_batch(tgen_handle_t *h, tgen_batch_result_t *out);

/* tgen_run_dual_split() — the two-port launch — is declared AFTER the BSTAT
 * block below, because it takes a tgen_bstat_t out-parameter and that type is
 * not defined yet here. Search for "tgen_run_dual_split -". */

/**
 * tgen_cycles_to_ns - Convert FPGA-side cycle count to nanoseconds using
 * TGEN_TIMER_HZ. Inlined so it's free to use in hot paths.
 */
static inline uint64_t tgen_cycles_to_ns(uint32_t cycles)
{
    return ((uint64_t)cycles * 1000000000ULL) / TGEN_TIMER_HZ;
}

/**
 * tgen_status_str - Human-readable label for a status code.
 * Always returns a non-NULL string.
 */
const char *tgen_status_str(tgen_status_t st);

/* ---- Single-cacheline convenience wrappers --------------------------------
 *
 * Each function issues exactly one 64-byte request at @addr (times=1,
 * stride=64) with the cache hint fixed to match the function name.
 * Write variants take a @pat seed; delta is forced to 0.
 * Extended-op variants send no data beat (pattern/wdata ignored by HW).
 *
 * @target_hdm picks host-attached vs HDM and is required to be correct
 * for the PA being accessed (see doc/hdm_wedge_issue.md).
 */

/* --- Read hints ----------------------------------------------------------- */

static inline int tgen_rd_nc(tgen_handle_t *h, uint64_t addr,
                              int target_hdm, tgen_status_t *out)
{
    return tgen_run_read(h, addr, 1, 64, TGEN_HINT_RD_NC, target_hdm, out);
}

static inline int tgen_rd_shared(tgen_handle_t *h, uint64_t addr,
                                 int target_hdm, tgen_status_t *out)
{
    return tgen_run_read(h, addr, 1, 64, TGEN_HINT_RD_SHARED, target_hdm, out);
}

static inline int tgen_rd_owned(tgen_handle_t *h, uint64_t addr,
                                int target_hdm, tgen_status_t *out)
{
    return tgen_run_read(h, addr, 1, 64, TGEN_HINT_RD_OWNED, target_hdm, out);
}

/* --- Write hints ---------------------------------------------------------- */

static inline int tgen_wr_nc(tgen_handle_t *h, uint64_t addr,
                              uint64_t pat, int target_hdm,
                              tgen_status_t *out)
{
    return tgen_run_write(h, addr, pat, 0, 1, 64, TGEN_HINT_WR_NC,
                          target_hdm, out);
}

static inline int tgen_wr_owned(tgen_handle_t *h, uint64_t addr,
                                uint64_t pat, int target_hdm,
                                tgen_status_t *out)
{
    return tgen_run_write(h, addr, pat, 0, 1, 64, TGEN_HINT_WR_OWNED,
                          target_hdm, out);
}

static inline int tgen_wr_nc_push(tgen_handle_t *h, uint64_t addr,
                                  uint64_t pat, int target_hdm,
                                  tgen_status_t *out)
{
    return tgen_run_write(h, addr, pat, 0, 1, 64, TGEN_HINT_WR_NC_PUSH,
                          target_hdm, out);
}

/* Same as tgen_wr_nc_push but skips the soft_reset in step 0, so current_id
 * (the awid source) carries over from the previous task. Diagnostic use:
 * lets back-to-back ItoMWrs issue with different awids without an RTL change. */
static inline int tgen_wr_nc_push_noreset(tgen_handle_t *h, uint64_t addr,
                                          uint64_t pat, int target_hdm,
                                          tgen_status_t *out)
{
    tgen_config_t cfg = {
        .address       = addr,
        .pattern       = pat,
        .pattern_delta = 0,
        .times         = 1,
        .stride        = 64,
        .cache_hint    = TGEN_HINT_WR_NC_PUSH,
        .is_write      = 1,
        .skip_reset    = 1,
        .target_hdm    = target_hdm,
    };
    return tgen_run(h, &cfg, out);
}

/* --- Extended operations (no data beat; pattern/wdata ignored by HW) ------
 *
 * Extended ops (Barrier, Flush*) are CXL.cache D2H messages that do not
 * carry an HDM address. Per IP user guide §2.2.2.2, the address bits are
 * irrelevant for these, and Target HDM is documented as a memory-target
 * selector — irrelevant for extended ops. Pass target_hdm=0 here.
 */

static inline int tgen_ext_barrier(tgen_handle_t *h, tgen_status_t *out)
{
    return tgen_run_write(h, 0, 0, 0, 1, 0, TGEN_HINT_EXT_BARRIER, 0, out);
}

static inline int tgen_ext_flush_line(tgen_handle_t *h, uint64_t addr,
                                      int target_hdm, tgen_status_t *out)
{
    return tgen_run_write(h, addr, 0, 0, 1, 0, TGEN_HINT_EXT_FLUSH_LINE,
                          target_hdm, out);
}

/* tgen_ext_flush_line_timed - "Flush Single DCOH Cache Line" with the FPGA
 * cycle count returned via @out_cycles.  Isolates one eviction D2H transaction:
 * for a host-address Shared line the IP issues a CleanEvictNoData (IP UG
 * §2.2.2.2 p19), so this measures that CleanEvictNoData round trip (request ->
 * host SF clear -> GO-I).  No trailing Write-Barrier is used: unlike a plain
 * write (whose B fires at DCOH commit), a flush's B-channel done fires when the
 * flush *completes*, so the raw task time is the eviction round trip. Mirrors
 * tgen_run_read_timed. */
static inline int tgen_ext_flush_line_timed(tgen_handle_t *h, uint64_t addr,
                                            int target_hdm, tgen_status_t *out,
                                            uint32_t *out_cycles)
{
    tgen_config_t cfg = {
        .address    = addr,
        .times      = 1,
        .stride     = 0,
        .cache_hint = TGEN_HINT_EXT_FLUSH_LINE,
        .is_write   = 1,
        .target_hdm = target_hdm,
    };
    return tgen_run_timed(h, &cfg, out, out_cycles);
}

static inline int tgen_ext_flush_host(tgen_handle_t *h, tgen_status_t *out)
{
    return tgen_run_write(h, 0, 0, 0, 1, 0, TGEN_HINT_EXT_FLUSH_HOST, 0, out);
}

static inline int tgen_ext_flush_dev(tgen_handle_t *h, tgen_status_t *out)
{
    return tgen_run_write(h, 0, 0, 0, 1, 0, TGEN_HINT_EXT_FLUSH_DEV, 0, out);
}

/* tgen_ext_flush_{host,dev}_timed - the two WHOLE-CACHE flushes with the FPGA
 * cycle count returned via @out_cycles. Same B-channel semantics as
 * tgen_ext_flush_line_timed: the done response fires when the walk *completes*,
 * so the task time is the whole eviction walk, not a commit.
 *
 * These carry no address (IP UG §2.2.2.2 p19: the DCOH walks its own cache), so
 * address and target_hdm are 0 — unlike the per-line flush, there is nothing to
 * target and no wedge invariant to satisfy.
 *
 * Cost note: the walk first drains every outstanding request on ALL AXI ports
 * and then stalls them until it finishes, so the measured time includes that
 * drain. Issue only on an idle generator. Worst case here is the full 4096-line
 * host cache in M; even fully serialized at ~425 ns/line that is ~1.7 ms, well
 * inside tgen_run_timed's 5 s abort and the 32-bit counter's ~10.7 s range. */
static inline int tgen_ext_flush_host_timed(tgen_handle_t *h, tgen_status_t *out,
                                            uint32_t *out_cycles)
{
    tgen_config_t cfg = {
        .address    = 0,
        .times      = 1,
        .stride     = 0,
        .cache_hint = TGEN_HINT_EXT_FLUSH_HOST,
        .is_write   = 1,
        .target_hdm = 0,
    };
    return tgen_run_timed(h, &cfg, out, out_cycles);
}

static inline int tgen_ext_flush_dev_timed(tgen_handle_t *h, tgen_status_t *out,
                                           uint32_t *out_cycles)
{
    tgen_config_t cfg = {
        .address    = 0,
        .times      = 1,
        .stride     = 0,
        .cache_hint = TGEN_HINT_EXT_FLUSH_DEV,
        .is_write   = 1,
        .target_hdm = 0,
    };
    return tgen_run_timed(h, &cfg, out, out_cycles);
}

/* ====================================================================== *
 *  Unified event trace — TGEN self-report readout frame                  *
 *                                                                        *
 *  Mirrors traffic_generator_pkg.sv (tgen_evt_t) and the TGEN_TRACE_*    *
 *  offsets served by traffic_generator_csr.sv. The traffic generator     *
 *  self-reports two beats per device op (issue + complete), each stamped *
 *  from the shared 48-bit timer; the host drains this frame alongside    *
 *  the CLST and HDM frames and merges by timestamp.                      *
 *  Spec: doc/specs/done/2026-06-26-unified-event-trace-host.md                *
 *  Hand-synced register map (no codegen) — keep adjacent to the RTL      *
 *  package in review; a silent drift misreads every beat.                *
 * ====================================================================== */

/* Absolute BAR offsets inside the TGEN slave (0x2C8..0x2E0, just past
 * TGEN_SOFT_RESET=0x2C0). 64-bit access only. */
#define TGEN_TRACE_STATUS    (TGEN_BASE + 0xC8u)  /* 0x2C8 RO: [2:0] state,[8] beat_valid,[63:32] seq */
#define TGEN_TRACE_DATA_LO   (TGEN_BASE + 0xD0u)  /* 0x2D0 RO: tgen_evt_t V[63:0]   */
#define TGEN_TRACE_DATA_HI   (TGEN_BASE + 0xD8u)  /* 0x2D8 RO: {ts[47:0], V[67:64]} */
#define TGEN_TRACE_BEAT_DONE (TGEN_BASE + 0xE0u)  /* 0x2E0 WO: write 1 to pop       */

/* Event kind (tgen_ev_kind_e in traffic_generator_pkg.sv). */
enum { TGEN_EV_ISSUE = 0, TGEN_EV_DONE = 1 };

/* One decoded TGEN trace beat. */
typedef struct {
    uint64_t ts;         /* 48-bit shared timestamp (ns = ts / 0.4)       */
    uint8_t  kind;       /* TGEN_EV_ISSUE / TGEN_EV_DONE                   */
    uint8_t  dir;        /* 0 = read, 1 = write                           */
    uint8_t  cache_hint; /* a{r,w}user[3:0] coherence hint                 */
    uint8_t  target_hdm; /* a{r,w}user[5] (from cmd cache_hint[6])         */
    uint8_t  d2h_bypass; /* a{r,w}user[4] D2HReq bypass                    */
    uint16_t op_id;      /* current_id — req<->rsp match / tiebreak        */
    uint64_t addr;       /* a{r,w}addr[51:6] — 46-bit line address         */
    uint8_t  resp;       /* rresp / bresp, valid on TGEN_EV_DONE           */
} tgen_evt_t;

/* 68-bit packed value V = {DATA_HI[15:0], DATA_LO[63:0]} (mirror tgen_evt_t,
 * MSB-first struct minus the leading timestamp):
 *   [67]    kind            [66]    dir
 *   [65:62] cache_hint      [61]    target_hdm      [60] d2h_bypass
 *   [59:48] op_id           [47:2]  addr (46 bits)  [1:0] resp
 * DATA_HI = {ts[47:0], V[67:64]}  ->  ts lives at [63:16]. */
static inline void tgen_trace_decode(uint64_t lo, uint64_t hi, tgen_evt_t *o)
{
    unsigned __int128 V = ((unsigned __int128)(uint16_t)(hi & 0xFFFFu) << 64) | lo;
    o->resp       = (uint8_t)(V & 0x3u);
    o->addr       = (uint64_t)((V >> 2)  & 0x3FFFFFFFFFFFULL);  /* 46 bits */
    o->op_id      = (uint16_t)((V >> 48) & 0xFFFu);
    o->d2h_bypass = (uint8_t)((V >> 60) & 0x1u);
    o->target_hdm = (uint8_t)((V >> 61) & 0x1u);
    o->cache_hint = (uint8_t)((V >> 62) & 0xFu);
    o->dir        = (uint8_t)((V >> 66) & 0x1u);
    o->kind       = (uint8_t)((V >> 67) & 0x1u);
    o->ts         = (hi >> 16) & 0xFFFFFFFFFFFFULL;             /* 48 bits */
}

/* ====================================================================== *
 *  Batch stats (BSTAT) — in-fabric counter snapshot frame                *
 *                                                                        *
 *  A 45-counter file in the AXI clock domain, sampled into a shadow bank *
 *  by a SHUTTER strobe and read out one index at a time. This is the     *
 *  wide instrument for a run whose op counters would wrap: the task      *
 *  counters are 32-bit (~10.7 s at 400 Mops/s), these are 64-bit.        *
 *  Register semantics: fpga_spec §4.10/§4.11; index list:                *
 *  traffic_generator_pkg.sv. Hand-synced with the RTL package, like the  *
 *  trace frame above — a silent drift misreads every counter.            *
 * ====================================================================== *
 *
 * WHY THIS EXISTS AND NOT TGEN_DBG_AXI_CHAN.
 *
 * BSTAT is the ONLY instrument that can answer "did port 0 actually offer a
 * request, and did it fire?". TGEN_DBG_AXI_CHAN cannot, on three separate
 * counts, and every one of them is structural:
 *   - it carries PORT 1 ONLY (traffic_generator_csr.sv wires axi1_* into all
 *     ten bits), so a two-port batch is half invisible to it;
 *   - it is a LIVE SNAPSHOT, not a counter. The host samples it by polling, so
 *     what it reports is duty at 10^2-10^3 arbitrary instants, and any rate
 *     derived from it is an estimate whose n must be quoted;
 *   - each of its ten bits crosses the 400 MHz -> 125 MHz boundary through its
 *     OWN 3-deep synchronizer. The bits are never guaranteed to come from the
 *     same 400 MHz cycle, so the conjunction the caller actually wants —
 *     "arvalid && !arready", i.e. a stall — can be assembled out of two
 *     different cycles. BSTAT computes that conjunction in the AXI domain,
 *     one cycle at a time, and counts it.
 * Use DBG_AXI_CHAN to eyeball a wedge. Use BSTAT to measure.
 * The answer to that question is tgen_bstat_p0_engaged(), below — asking it is
 * not the same as reading it, and the two ways a port-0 row can be worthless
 * look identical in the raw counters.
 *
 * THE SEQUENCE IS ARM -> RUN -> SHUTTER -> READ.
 *
 *   1. tgen_bstat_arm()               zero the 45 counters and arm
 *   2. launch the batch and let it run (counting starts at the FIRST task
 *      launch after arming, so the host's MMIO ramp-up is never in the window)
 *   3. tgen_bstat_snapshot()          latch all 45 into the shadow, read them
 *
 * Three traps in that sequence, all silent:
 *   - A CLST GLOBAL START WIPES BSTAT. The RTL folds global_start_pulse into
 *     the same disarm strobe as global_reset (clst_monitor.sv), so the
 *     canonical trace-start pair (write 3 then 1 to the CLST global control)
 *     zeroes AND disarms the counters. Always arm AFTER starting the trace.
 *   - CLEAR_ARM does not clear the SHADOW bank. Reading VAL after an arm but
 *     before a shutter returns the PREVIOUS snapshot, with nothing to say so.
 *     Never read VAL except through tgen_bstat_snapshot().
 *   - An accepted RESET_BOTH also disarms, but only when the controller was
 *     idle when it popped. A reset accepted mid-run leaves BSTAT armed and
 *     counting, and its own completion push still increments BAT_TASKS_DONE.
 *
 * WHERE THE ACHIEVED RATE COMES FROM.
 *
 * TGEN_RATE is an upper bound on OFFERED load and nothing more — see the
 * issue-rate-cap block above. The rate a row publishes must come from the
 * counters: BAT_OPS_DONE / (BAT_CYCLES / 400e6), which is tgen_bstat_mops().
 * BAT_OPS_ISSUED / BAT_CYCLES is the companion figure and answers a different
 * question — how much load the generator managed to OFFER — so a gap between
 * the two is the backpressure, not an error.
 *
 * A ROW THAT FAILS AN IDENTITY CHECK IS NOT A MEASUREMENT.
 *
 * tgen_bstat_check_identities() re-derives relations the RTL guarantees by
 * construction. If one of them does not hold, the snapshot is inconsistent —
 * a torn readout, a wrapped in-flight counter, a batch that never launched —
 * and every figure in it, including the headline rate, is void. Such a row
 * must be dropped or flagged, never published. That is the whole point of
 * shipping the check next to the reader.
 */

/* Absolute BAR offsets, continuing past TGEN_TRACE_BEAT_DONE=0x2E0.
 *   CTRL write: [0] CLEAR_ARM strobe, [1] SHUTTER strobe. Both are write-1
 *               one-shots (the CSR flips an internal toggle), NOT level bits,
 *               and they are not byteenable-masked. Issue them as two separate
 *               writes: the two toggles cross the CSR->AXI clock boundary
 *               through independent synchronizers, so setting both in one
 *               write can latch the shadow from the pre-clear counters.
 *   CTRL read:  [7:0] snapshot seq (already gray-decoded to binary by the CSR
 *               — do NOT decode again), [8] snapshot pending.
 *   SEL:        RW [5:0]. 45 of the 64 indices are used; SEL >= 45 reads 0
 *               with no error, indistinguishable from a real 0.
 *   VAL:        RO 64-bit shadow[SEL]. */
#define TGEN_BSTAT_CTRL_REG  (TGEN_BASE + 0xE8u)  /* 0x2E8 RW: strobes / seq+pending */
#define TGEN_BSTAT_SEL_REG   (TGEN_BASE + 0xF0u)  /* 0x2F0 RW: [5:0] counter index   */
#define TGEN_BSTAT_VAL_REG   (TGEN_BASE + 0xF8u)  /* 0x2F8 RO: shadow[SEL]           */

/* CTRL bit positions. Write side = one-shot strobes, read side = status; they
 * are two different registers sharing one address, which is why CTRL must
 * never be read-modify-written (see tgen_bstat_arm()). */
#define TGEN_BSTAT_CTRL_CLEAR_ARM  (1u << 0)   /* write-1: zero + arm            */
#define TGEN_BSTAT_CTRL_SHUTTER    (1u << 1)   /* write-1: latch shadow bank     */
#define TGEN_BSTAT_CTRL_SEQ_MASK   0xFFu       /* read [7:0]: shutter seq, mod 256 */
#define TGEN_BSTAT_CTRL_PENDING    (1u << 8)   /* read [8]: shutter not landed yet */

/* ---- Counter indices -----------------------------------------------------
 *
 * VERBATIM MIRROR of traffic_generator_pkg.sv (localparams TGEN_BSTAT_N,
 * BSTAT_*). The RTL package is the authority here, NOT
 * doc/specs/2026-08-07-tgen-batch-stats-rtl-spec.md — that spec's §2 table
 * still says 29 counters and a 5-bit SEL. It predates the replicated engine,
 * so it is missing the whole port-0 channel bank and the underflow flag. A
 * host built against it would read port 0's counters as out of range (SEL >=
 * 45 returns a silent 0) and never notice.
 *
 * The two 15-entry channel banks are (channel-major, then valid/stall/fire):
 *     base+0..2   AR valid, stall, fire      base+3..5   AW valid, stall, fire
 *     base+6..8   W  valid, stall, fire      base+9..11  R  valid, stall, fire
 *     base+12..14 B  valid, stall, fire
 * Do not hand-compute that arithmetic at a call site — use tgen_bstat_idx().
 */
enum {
    TGEN_BSTAT_BAT_CYCLES         =  0, /* every armed+counting cycle; free-runs
                                         * across task gaps and across tasks    */
    TGEN_BSTAT_BAT_BUSY_CYCLES    =  1, /* cycles with the controller not idle   */
    TGEN_BSTAT_BAT_TASKS_DONE     =  2, /* response packets pushed — INCLUDES a
                                         * refusal and a mid-run reset-done, so
                                         * it is not "tasks that ran"            */
    TGEN_BSTAT_BAT_OPS_ISSUED     =  3, /* AR fires + NON-BARRIER AW fires       */
    TGEN_BSTAT_BAT_OPS_DONE       =  4, /* R-last fires + NON-BARRIER B fires    */

    TGEN_BSTAT_P1_CH_BASE         =  5, /* port 1 (axi1_*) channel bank, 15 wide */

    TGEN_BSTAT_RD_INFLIGHT_ACC    = 20, /* Σ read occupancy per cycle, JOINT over
                                         * both ports. ACC / Σ AR_FIRE is the
                                         * mean issue->complete latency in PLD
                                         * cycles (Little's law)                 */
    TGEN_BSTAT_WR_INFLIGHT_ACC    = 21, /* same, write side                      */
    TGEN_BSTAT_RD_INFLIGHT_MAX    = 22, /* watermark of read occupancy           */
    TGEN_BSTAT_WR_INFLIGHT_MAX    = 23, /* watermark of write occupancy          */

    TGEN_BSTAT_ST_IDLE_CYCLES     = 24, /* the four residency buckets are one-hot */
    TGEN_BSTAT_ST_EXEC_CYCLES     = 25,
    TGEN_BSTAT_ST_WAIT_CYCLES     = 26,
    TGEN_BSTAT_ST_PUSH_CYCLES     = 27,
    TGEN_BSTAT_IDLE_CMD_EMPTY     = 28, /* idle AND command FIFO empty = the host
                                         * requeue gap, i.e. our own dead time   */

    TGEN_BSTAT_P0_CH_BASE         = 29, /* port 0 (axi0_*) channel bank, 15 wide */

    TGEN_BSTAT_INFLIGHT_UNDERFLOW = 44, /* STICKY FLAG, set to 1 — not a count.
                                         * Nonzero voids every occupancy and
                                         * Little's-law figure in the batch      */
    TGEN_BSTAT_N                  = 45,
};

/* AXI channel, in the RTL's bank order. */
typedef enum {
    TGEN_BSTAT_CH_AR = 0,
    TGEN_BSTAT_CH_AW,
    TGEN_BSTAT_CH_W,
    TGEN_BSTAT_CH_R,
    TGEN_BSTAT_CH_B,
    TGEN_BSTAT_CH_N
} tgen_bstat_ch_t;

/* Per-channel counter kind, in the RTL's bank order. VALID counts every cycle
 * the channel offered; STALL the subset the peer did not accept; FIRE the
 * subset it did. VALID == STALL + FIRE by construction. */
typedef enum {
    TGEN_BSTAT_VALID = 0,
    TGEN_BSTAT_STALL,
    TGEN_BSTAT_FIRE,
    TGEN_BSTAT_KIND_N
} tgen_bstat_kind_t;

/**
 * tgen_bstat_idx - Counter index for one per-port channel counter.
 *
 * @port: 1 = axi1_* (the historical single-port engine), 0 = axi0_*.
 *
 * The only supported way to reach a channel bank. Hand-written
 * "TGEN_BSTAT_P0_CH_BASE + 7" is how a bank gets read off by one, and an
 * off-by-one here reads a real counter of a different channel — it does not
 * fail, it lies.
 */
static inline int tgen_bstat_idx(int port, tgen_bstat_ch_t ch,
                                 tgen_bstat_kind_t k)
{
    return (port ? TGEN_BSTAT_P1_CH_BASE : TGEN_BSTAT_P0_CH_BASE)
         + (int)ch * (int)TGEN_BSTAT_KIND_N + (int)k;
}

/* One shutter's worth of counters — the whole file, read out in index order. */
typedef struct {
    uint64_t c[TGEN_BSTAT_N];
} tgen_bstat_t;

/**
 * tgen_bstat_ch - Read one per-port channel counter out of a snapshot.
 * Sugar over tgen_bstat_idx(); no bounds check, the enums are the bound.
 */
static inline uint64_t tgen_bstat_ch(const tgen_bstat_t *b, int port,
                                     tgen_bstat_ch_t ch, tgen_bstat_kind_t k)
{
    return b->c[tgen_bstat_idx(port, ch, k)];
}

/**
 * tgen_bstat_mops - Achieved throughput of the batch, in Mops/s.
 *
 * BAT_OPS_DONE / (BAT_CYCLES / TGEN_PLD_CLK_HZ). COMPLETED ops over the whole
 * armed window, so it already includes every gap: fences, task requeue, and
 * the host's own dead time between tasks (TGEN_BSTAT_IDLE_CMD_EMPTY is that
 * last term, if you need to separate it out).
 *
 * This is the number a bandwidth row publishes. TGEN_RATE is what was asked
 * for; this is what happened. Returns 0.0 on an empty window rather than
 * dividing by zero — a zero-cycle snapshot is caught by
 * tgen_bstat_check_identities(), which is where it should be handled.
 */
static inline double tgen_bstat_mops(const tgen_bstat_t *b)
{
    return b->c[TGEN_BSTAT_BAT_CYCLES] == 0
         ? 0.0
         : (double)b->c[TGEN_BSTAT_BAT_OPS_DONE]
           * (TGEN_PLD_CLK_HZ / 1e6) / (double)b->c[TGEN_BSTAT_BAT_CYCLES];
}

/**
 * tgen_bstat_accum - Merge one pass's snapshot @b into the running total @acc.
 *
 * PURE, and the only correct way to add BSTAT windows together. It exists for
 * --repeat-with-setup, where the measurement is R separate armed windows (one
 * per rebuilt pass) and the row publishes their sum. Summing the struct field
 * by field would be wrong on three of the 45 counters, and wrong in a way that
 * reads as a plausible number:
 *
 *   RD_INFLIGHT_MAX / WR_INFLIGHT_MAX are WATERMARKS -- the deepest the queue
 *   ever got, not a total. Summing them HIDES the one thing they are read for:
 *   a leaked TGEN_MODE[0] pins each engine to one outstanding request, whose
 *   tell is a watermark of a handful, and a handful summed over 50 passes is
 *   a few hundred, i.e. exactly what a healthy wide-open stream looks like.
 *   The check that catches the leak would then pass on the row it exists to
 *   fail.
 *
 *   INFLIGHT_UNDERFLOW is a STICKY FLAG, not a count. Summed it becomes "how
 *   many passes were corrupt", which no reader of the name expects; ORed it
 *   stays the yes/no the identity check compares against 0.
 *
 * Everything else is a free-running count over the armed window, so the sum is
 * exactly the count over the union of the windows -- and because every relation
 * tgen_bstat_check_identities() tests is either linear (VALID == STALL + FIRE,
 * the one-hot residency sum, busy == !idle) or a bound between linear terms,
 * all of them survive the sum. The gaps BETWEEN passes are the only thing lost:
 * BAT_CYCLES then spans the measured windows, not the rebuilds between them, so
 * an accumulated tgen_bstat_mops() is a rate over armed time and NOT over the
 * caller's end-to-end wall clock. Report that wall separately.
 *
 * Adding an all-zero @b (a pass whose shutter failed) would silently pass the
 * identity check while diluting nothing, so the caller must track validity
 * itself -- AND the per-pass ok flags -- rather than inferring it from here.
 */
static inline void tgen_bstat_accum(tgen_bstat_t *acc, const tgen_bstat_t *b)
{
    for (int i = 0; i < (int)TGEN_BSTAT_N; i++) {
        switch (i) {
        case TGEN_BSTAT_RD_INFLIGHT_MAX:
        case TGEN_BSTAT_WR_INFLIGHT_MAX:
            if (b->c[i] > acc->c[i]) acc->c[i] = b->c[i];
            break;
        case TGEN_BSTAT_INFLIGHT_UNDERFLOW:
            acc->c[i] |= b->c[i];
            break;
        default:
            acc->c[i] += b->c[i];
            break;
        }
    }
}

/**
 * tgen_bstat_arm - Zero all 45 counters and arm them.
 *
 * Writes the CLEAR_ARM strobe. Counting does not start here: it starts at the
 * first task launch after arming, so the window never contains the host's
 * MMIO programming sequence.
 *
 * Does NOT clear the shadow bank — a VAL read taken between this call and the
 * next shutter returns the previous snapshot. And remember that a CLST global
 * START disarms us again, so arm after starting a trace, never before.
 *
 * Returns 0 on success, -1 on register I/O error.
 */
int tgen_bstat_arm(tgen_handle_t *h);

/**
 * tgen_bstat_snapshot - Latch the live counters and read all 45 back.
 *
 * @out:        receives the whole counter file, indexed by the TGEN_BSTAT_*
 *              enum. Untouched on failure.
 * @timeout_ms: bound on the shutter-landed poll. The strobe crosses two
 *              synchronizers and the sequence number crosses back, all well
 *              under one MMIO round trip, so the first poll normally already
 *              shows it landed; 10 ms is generous.
 *
 * Issues the SHUTTER strobe, waits for the snapshot to land, then walks
 * SEL = 0..TGEN_BSTAT_N-1 reading VAL. The live counters keep running across
 * all of this — a shutter is a sample, not a stop — so mid-run interval
 * snapshots are legal and each one is internally consistent (the RTL latches
 * all 45 on one edge).
 *
 * "Landed" is BOTH of the RTL's conditions, not just the pending bit: pending
 * clear AND the sequence number advanced past what it read before the strobe.
 * Pending alone is not enough, because it is also clear before any shutter has
 * ever been issued.
 *
 * Returns 0 on success, -1 on register I/O error or timeout.
 */
int tgen_bstat_snapshot(tgen_handle_t *h, tgen_bstat_t *out,
                        uint32_t timeout_ms);

/**
 * tgen_bstat_sample - Latch the live counters and read back only @n of them.
 *
 * @idx:        counter indices (the TGEN_BSTAT_* enum), @n of them.
 * @out:        receives @n values, in the order @idx names them.
 * @timeout_ms: same shutter-landed bound as tgen_bstat_snapshot().
 *
 * SAME SHUTTER, FEWER READS. tgen_bstat_snapshot() costs 45 SEL/VAL pairs — 91
 * MMIO round trips, order 140 us on this frame — which is far too coarse to be
 * the WINDOW of a sampled measurement. Three counters cost 8 round trips, order
 * 12 us, and that is short enough that consecutive samples bracket a few tens
 * of device ops instead of a few thousand.
 *
 * The RTL latches all 45 on one edge, so the values are mutually consistent
 * whichever subset is read, and the live counters keep running — a shutter is a
 * sample, not a stop. Deltas between consecutive calls are therefore exact.
 *
 * THIS IS A SAMPLER, NOT AN AUDIT. It cannot run
 * tgen_bstat_check_identities(), so a run that publishes sampled windows must
 * still take a full snapshot at each end of the window and check those.
 *
 * Returns 0 on success, -1 on a bad index, I/O error or timeout.
 */
int tgen_bstat_sample(tgen_handle_t *h, const int *idx, int n,
                      uint64_t *out, uint32_t timeout_ms);

/**
 * tgen_bstat_check_identities - Re-derive the relations the RTL guarantees.
 *
 * @why:     receives a short human-readable reason on failure, naming the
 *           exact counters and their values. May be NULL.
 * @why_len: size of @why.
 *
 * PURE — no MMIO, no handle — so it is unit-testable with no hardware, and so
 * an analysis script can re-run it over a stored CSV row.
 *
 * A failure means the snapshot is not self-consistent, and therefore is not a
 * measurement: drop or flag the row, do not publish any figure from it.
 *
 * Checks, all exact in the RTL:
 *   - VALID == STALL + FIRE, for all five channels on both ports;
 *   - ST_IDLE + ST_EXEC + ST_WAIT + ST_PUSH == BAT_CYCLES (the four residency
 *     terms are one-hot at the controller level);
 *   - BAT_BUSY_CYCLES == ST_EXEC + ST_WAIT + ST_PUSH (busy is exactly !idle);
 *   - INFLIGHT_UNDERFLOW == 0;
 *   - BAT_CYCLES != 0 — not an RTL identity, the empty-batch guard. An all-zero
 *     snapshot satisfies every relation above vacuously, and that is exactly
 *     what a wiped-by-CLST-START or armed-but-never-launched batch looks like.
 *
 * TWO RELATIONS ARE DELIBERATELY CHECKED AS BOUNDS, NOT EQUALITIES, because
 * as equalities they are FALSE in the RTL:
 *   - BAT_OPS_ISSUED counts AR fires plus aw fires that are NOT fence
 *     barriers, while the channel bank's AW_FIRE counts barrier handshakes
 *     too. Under TGEN_MODE_FENCE_WRITES the two legitimately differ by one
 *     per injected barrier. Checked as
 *     Σ AR_FIRE <= BAT_OPS_ISSUED <= Σ AR_FIRE + Σ AW_FIRE.
 *   - BAT_OPS_DONE counts R fires QUALIFIED BY RLAST plus non-barrier B
 *     fires, while the channel bank's R_FIRE ignores rlast and B_FIRE
 *     includes the barrier's B. Equality holds today only because this
 *     engine always issues arlen=0 — a burst length the host cannot verify.
 *     Checked as BAT_OPS_DONE <= Σ R_FIRE + Σ B_FIRE.
 *
 * Returns 0 when every check passes, -1 otherwise.
 */
int tgen_bstat_check_identities(const tgen_bstat_t *b,
                                char *why, size_t why_len);

/* ---- "Did the second port engage?" ---------------------------------------
 *
 * The dual-port question BSTAT exists to answer, and the reason it is a
 * function rather than a note: the two ways a port-0 row can be worthless are
 * indistinguishable to every other check in this header. Both of these
 * snapshots satisfy VALID == STALL + FIRE, pass tgen_bstat_check_identities()
 * with an empty @why, and yield a plausible tgen_bstat_mops() from port 1
 * alone:
 *
 *   P0 AR valid=0     stall=0      fire=0   — port 0 never offered anything
 *   P0 AR valid=50000 stall=50000  fire=0   — port 0 offered, nothing fired
 *
 * The first is a bug in the caller's launch sequence and the row must be
 * thrown away. The second is a real hardware result about the CXL IP / DCOH.
 * Published side by side they read identically, so the classification belongs
 * next to the counters. Rules verbatim from §7 of
 * doc/specs/2026-08-12-tgen-command-port-host-driver.md.
 */
typedef enum {
    TGEN_P0_ENGAGED = 0,        /* AR valid > 0 and AR fire > 0: port 0
                                 * offered and was accepted. A dual-port row
                                 * is only a dual-port row in this state.     */
    TGEN_P0_REFUSED_DOWNSTREAM,  /* AR valid > 0, AR fire ~0: everything port
                                 * 0 offered was refused downstream. A
                                 * FINDING about the CXL IP / DCOH, not an
                                 * error — report it, do not discard it.      */
    TGEN_P0_NEVER_OFFERED,       /* AR valid ~0: port 0 was never armed or
                                 * never started. A HOST/RTL CONFIGURATION
                                 * BUG, not a hardware result. Discard the
                                 * row; do not read it as "the IP refused".   */
} tgen_p0_verdict_t;

/**
 * tgen_bstat_p0_engaged - Classify port 0's participation in a batch.
 *
 * @why:     receives a one-line reading with the three counters in it, so a
 *           log carries the numbers the verdict was made from. May be NULL.
 * @why_len: size of @why.
 *
 * PURE — no MMIO, no handle. The spec says "near 0" for both counters, and the
 * two halves are made concrete differently because only one of them has an
 * honest denominator:
 *
 *   AR FIRE   "near 0" = below TGEN_P0_FIRE_FLOOR_NUM/DEN of AR VALID. The
 *             offered count IS the denominator, so this is a real fraction.
 *   AR VALID  "near 0" = exactly 0. There is nothing to divide by — port 1's
 *             count is not a denominator (a port-0-only batch leaves it at 0)
 *             and neither is the cycle count. A small nonzero VALID is
 *             therefore reported as REFUSED_DOWNSTREAM with the raw numbers in
 *             @why, which is the reading that does not throw a real finding
 *             away; the numbers are there for a reader who disagrees.
 *
 * Returns the verdict. There is no failure return — every snapshot has one.
 */
tgen_p0_verdict_t tgen_bstat_p0_engaged(const tgen_bstat_t *b,
                                        char *why, size_t why_len);

/**
 * tgen_run_dual_split - Run ONE logical bandwidth request across both ports.
 *
 * Turns (@addr, @times, @stride) into the even/odd disjoint streams of
 * fpga_spec §4.11, so the union of the two ports' addresses is exactly the
 * single-port walk that the same parameters would have produced:
 *
 *     port 1: addr,          ceil(times/2),  2*stride
 *     port 0: addr + stride, floor(times/2), 2*stride
 *
 * @mops_p1 / @mops_p0: per-port offered-load caps in Mops/s, 0 for unpaced.
 *        Each is clamped at 400 by the RTL, so the aggregate range is 0-800.
 * @out:   both ports' records (may be NULL).
 * @bstat: batch-stats snapshot of THIS run (may be NULL). See below — this is
 *         an out-parameter and not a caller duty, for the same reason
 *         tgen_active_bw_run()'s is.
 * @timeout_ms: wait budget, 0 for the TGEN_BATCH_WAIT_MS default. A dual-port
 *         batch of N ops needs at least N / 800e6 seconds even if nothing goes
 *         wrong, so a large @times needs a matching budget or a healthy run
 *         aborts looking like a wedge.
 *
 * The RTL does not rebalance: if one port is slower, it finishes later and
 * its own req_counter still reaches exactly what it was given. That is
 * deliberate — the measurement question is aggregate bandwidth, not
 * line-granular load balancing.
 *
 * WHY @bstat IS AN OUT-PARAMETER AND NOT THE CALLER'S JOB
 *
 * The obvious sequence — tgen_bstat_arm(), then this function, then
 * tgen_bstat_snapshot() — CANNOT WORK, and fails silently rather than loudly.
 * This function's first hardware action is tgen_reset(), and
 * traffic_generator_axi.sv:494 folds a reset into bstat_disarm_strobe:
 *
 *     bstat_disarm_strobe = global_reset_strobe || ...
 *     armed <= clear_arm_strobe && !disarm_strobe;     (bstat.sv:73)
 *
 * so the reset zeroes the 45 counters and clears `armed`. A caller who armed
 * immediately before the call would read an all-zero snapshot and conclude the
 * ports never fired — the exact opposite of the truth, on the one question
 * BSTAT exists to answer. There is no point between the internal reset and the
 * launch that a caller can reach, so the arm lives inside.
 *
 * The arm is unconditional even for @bstat == NULL: the reset already wiped the
 * counters, so leaving them disarmed would only hand the next user a dead file.
 *
 * BSTAT IS THE ONLY INSTRUMENT THAT CAN PROVE PORT 0 FIRED. TGEN_DBG_AXI_CHAN
 * is a live port-1 host-poll snapshot, so it cannot answer it even in
 * principle. Pass @bstat and read tgen_bstat_p0_engaged() before believing any
 * aggregate rate this function reports.
 *
 * Returns 0 on aggregate SUCCESS, -1 otherwise.
 */
int tgen_run_dual_split(tgen_handle_t *h,
                        uint64_t addr, uint32_t times, uint32_t stride,
                        uint8_t hint4, int is_write, int target_hdm,
                        double mops_p1, double mops_p0,
                        tgen_batch_result_t *out,
                        tgen_bstat_t *bstat, uint32_t timeout_ms);

/* "AR fire near 0" = fewer than 1/1000 of the requests port 0 offered were
 * accepted. Deliberately generous: the question this answers is "did the port
 * participate at all", and a port that fired 0.1 % of what it offered did not.
 * A partial-acceptance row is TGEN_P0_ENGAGED and is a bandwidth question, not
 * an engagement one — read it off AR STALL. */
#define TGEN_P0_FIRE_FLOOR_NUM  1u
#define TGEN_P0_FIRE_FLOOR_DEN  1000u

/* ---- The reset-free two-port launch, for a MULTI-TASK stream ------------ */

/* TGEN_CMD_REG readback (traffic_generator_csr.sv:512):
 *     {55'h0, cmd_pending, 5'h0, cmd_kind_r}
 * so bit 8 is the CSR's one-deep command-pending flag. It is set by the host's
 * write to TGEN_CMD_REG and cleared on the cycle the CSR pushes that command
 * into the CSR->AXI FIFO. */
#define TGEN_CMD_KIND_MASK      0x7ull
#define TGEN_CMD_PENDING        (1ull << 8)

/**
 * tgen_cmd_settled - Poll TGEN_CMD_REG until cmd_pending is clear.
 *
 * WHY THIS EXISTS AND WHY DEVICE_READY CANNOT REPLACE IT.
 *
 * The CSR holds exactly ONE pending command (`cmd_pending` is a single bit,
 * `cmd_kind_r` a single 3-bit register), and the packet it pushes is built
 * COMBINATIONALLY from the live config registers. So between writing
 * TGEN_CMD_REG and the push landing, two things are unsafe:
 *   - writing TGEN_CMD_REG again  -> cmd_kind_r is overwritten and one of the
 *     two commands is silently lost;
 *   - writing TGEN_TIMES/ADDRESS  -> the not-yet-pushed packet picks up the
 *     NEXT leg's payload, so both engines run the same half of the walk and
 *     the other half is never issued. Nothing reports this: the batch
 *     completes SUCCESS with the right op count.
 *
 * tgen_check_ready() cannot be used for the wait, because DEVICE_READY is
 * gated on `axi_engine_idle` and reads 0 for the whole of a running batch —
 * which is exactly when a queued chain wants to program the next one.
 *
 * @timeout_ms: 0 for the TGEN_BATCH_WAIT_MS default.
 * Returns 0 when the flag is clear, -1 on I/O error or timeout.
 */
int tgen_cmd_settled(tgen_handle_t *h, uint32_t timeout_ms);

/**
 * tgen_dual_launch - Arm both engines from @c1 / @c0 and start them, with NO
 * reset and NO wait.
 *
 * This is tgen_run_dual_split()'s launch half, exposed on its own so a
 * STREAM can pay the reset once instead of once per task. That is not a
 * micro-optimisation: tgen_reset() is folded into bstat_disarm_strobe
 * (traffic_generator_axi.sv:494), so a per-task reset would zero the 45 BSTAT
 * counters between every task and make a stream's per-port ar_fire/ar_stall
 * unreadable — which is the one thing only BSTAT can report.
 *
 * The caller therefore owns the sequence:
 *     tgen_reset -> tgen_check_ready -> tgen_set_mode -> tgen_bstat_arm
 *     -> [ tgen_dual_launch -> wait -> ack ] * N
 *     -> tgen_bstat_snapshot
 *
 * @c1 / @c0 are used WHOLE: this writes the full config bank for each leg, so
 * the two legs may differ in every field the bank holds (address, times,
 * stride, hint, is_write, target_hdm, d2h_bypass, mops, pressure_ops). Making
 * them disagree about coherence intent is almost always a bug — the even/odd
 * split in tgen_run_dual_split() differs only in address, times and rate — but
 * this layer does not police it, because a deliberate asymmetric two-port
 * corner is a legitimate experiment.
 *
 * @c0 may be NULL, or carry times == 0: port 0 is then left unarmed and the
 * START_BOTH runs port 1 alone. That is the single-port arm of a dual-port
 * sweep, taken through the SAME command path so the two arms differ in port
 * count and nothing else.
 *
 * @c1 MAY BE NULL THE SAME WAY (2026-08-24), and then port 1 is the unarmed
 * one. The two rules are deliberately mirror images: the caller decides which
 * engine is idle, and neither choice takes a different code path. It exists
 * for ldir_sf_busy's host rows, where the PROBE is a host thread and the
 * device is only the pressure — port 0 walks its arena and port 1 has nothing
 * to do (ds 2026-08-21-ldir-sf-busy §8.5 step 7). Arming port 1 with a
 * throwaway task instead would put device reads on CHA X that no counter in
 * that experiment attributes to anything.
 *
 * BOTH NULL (or both times == 0) IS REFUSED with -1, rather than becoming a
 * START_BOTH over two stale banks that reports SUCCESS.
 *
 * TGEN_MODE is NOT written here — it is not part of the config bank the
 * command packet snapshots per leg, it is one sticky register shared by both
 * engines. The caller pins it once, before arming BSTAT.
 *
 * REFUSALS THE RTL WILL MAKE, which this call cannot see coming: a two-port
 * start is refused outright while the shared CLST timeline is running
 * (`two_port_run && global_running`, traffic_generator_axi.sv:255), because
 * the trace ring takes one beat per cycle and two engines are two beat
 * sources. A refusal arrives as TGEN_STATUS_REFUSED on the completion, with
 * no AR issued. Do not start a unified trace around a two-port stream.
 *
 * @timeout_ms: budget for the two internal cmd_pending waits, 0 for the
 *              default. It does NOT cover the batch — the caller waits.
 *
 * Returns 0 on success, -1 on I/O error or timeout.
 */
int tgen_dual_launch(tgen_handle_t *h, const tgen_config_t *c1,
                     const tgen_config_t *c0, uint32_t timeout_ms);

/* Pass as @mode1 / @mode0 to leave the sticky TGEN_MODE register alone for that
 * leg. Any value >= 0 is written before that leg's CONFIG command. */
#define TGEN_MODE_INHERIT (-1)

/**
 * tgen_dual_launch_modes - tgen_dual_launch() with a PER-LEG issue mode.
 *
 * TGEN_MODE is one host-visible register, but it is NOT one shared setting:
 * traffic_generator_csr.sv:322 folds it into the command packet
 * (`cmd_data.cfg.mode = cfg_mode`), which CONFIG_P1 / CONFIG_P0 snapshot at
 * ENQUEUE time. So writing it between the two CONFIG commands gives the two
 * engines different modes inside one batch — fpga_spec §4.6's "all four bits
 * are per engine". tgen_dual_launch() cannot express that because it writes
 * the config bank and enqueues both commands itself.
 *
 * The asymmetric corner this exists for: port 1 in TGEN_MODE_SERIALIZE as a
 * one-outstanding latency victim, port 0 open-loop and rate-capped as the load.
 * A serialized engine's throughput IS its inverse latency, so the victim's
 * latency comes out of that port's own AR_FIRE counter with no joint counter
 * and no second instrument.
 *
 * @mode1/@mode0: the TGEN_MODE word for that leg, or TGEN_MODE_INHERIT to
 *                leave the register as the caller last set it. Port 0's mode
 *                is only written when port 0 is actually armed (@c0 non-NULL
 *                with times > 0).
 *
 * EVERY CAVEAT OF tgen_dual_launch() STILL APPLIES — no reset, no wait, the
 * caller owns reset/arm/wait/ack, and a two-port start is refused outright
 * while the shared CLST timeline is running.
 *
 * NOTE THE REGISTER IS LEFT AS THE LAST LEG SET IT. This call does not restore
 * it, because the next launch is expected to set what it needs. A caller that
 * mixes this with paths relying on the sticky value must pin it itself.
 *
 * Returns 0 on success, -1 on I/O error or timeout.
 */
int tgen_dual_launch_modes(tgen_handle_t *h,
                           const tgen_config_t *c1, int mode1,
                           const tgen_config_t *c0, int mode0,
                           uint32_t timeout_ms);

/**
 * tgen_dual_split_cfg - Fill @c1 / @c0 with the even/odd halves of the single
 * -port walk (@addr, @times, @stride), leaving every other field of @proto
 * alone.
 *
 *     port 1: addr,          ceil(times/2),  2*stride
 *     port 0: addr + stride, floor(times/2), 2*stride
 *
 * The union of the two streams is EXACTLY the walk @proto would have produced
 * on one port, which is what makes a single-vs-dual pair a controlled
 * comparison: same lines, same order within a port, same working set. Port 1
 * takes the ceiling, so times == 1 degenerates to "port 1 only" and port 0 is
 * handed no work rather than a zero-length task.
 *
 * Shared with tgen_run_dual_split() so the split arithmetic has one home.
 */
void tgen_dual_split_cfg(const tgen_config_t *proto,
                         uint64_t addr, uint32_t times, uint32_t stride,
                         tgen_config_t *c1, tgen_config_t *c0);

/**
 * tgen_dual_halves_cfg - Fill @c1 / @c0 with the two CONTIGUOUS halves of the
 * single-port walk (@addr, @times, @stride), leaving every other field of the
 * two prototypes alone.
 *
 *     port 1: addr,                          ceil(times/2),  stride
 *     port 0: addr + ceil(times/2)*stride,   floor(times/2), stride
 *
 * THE DIFFERENCE FROM tgen_dual_split_cfg, and the only reason this exists:
 * the even/odd split interleaves the two engines over the SAME lines, which is
 * exactly right when both ports do the same thing and wrong the moment they do
 * not. Two contiguous halves are DISJOINT address ranges, so port 1 may read
 * while port 0 writes without the two ever meeting on a line — there is no
 * read-vs-write order on any address, and neither port's result depends on the
 * other's timing. That is what makes a one-read-one-write row a bandwidth
 * measurement instead of a coherence one.
 *
 * TWO PROTOTYPES, not one. @proto1 and @proto0 carry the per-port hint,
 * direction and pattern; everything the halves arithmetic touches (address,
 * times, stride) is overwritten here. Pass the same pointer twice for a
 * same-direction contiguous split.
 *
 * Port 1 takes the ceiling, so times == 1 degenerates to "port 1 only" and
 * port 0 is handed no work rather than a zero-length task — the same
 * convention tgen_dual_split_cfg uses, so a caller may switch between them
 * without a second special case.
 *
 * WHAT THE CALLER STILL OWNS: the two halves complete independently but the
 * BATCH does not retire until both engines are done, so a port that finishes
 * its half early sits idle for the remainder of the task. Its FIRE count is
 * unchanged and its STALL count stays 0, so the tell is a per-port rate below
 * solo with stall_frac ~ 0 — idle, not backpressure. Do not read a
 * one-read-one-write row's per-port rates without that check.
 */
void tgen_dual_halves_cfg(const tgen_config_t *proto1,
                          const tgen_config_t *proto0,
                          uint64_t addr, uint32_t times, uint32_t stride,
                          tgen_config_t *c1, tgen_config_t *c0);

/* ====================================================================== *
 *  Active-set pressure — the device as a controllable interference source *
 *                                                                        *
 *  TGEN_MODE_PRESSURE turns the generator from "issue N ops and stop"    *
 *  into "re-read these N lines forever". TGEN_TIMES stops being an op    *
 *  count and becomes the ACTIVE-SET SIZE; the op count moves to          *
 *  TGEN_PRESSURE_OPS. Register semantics: fpga_spec §4.12.               *
 * ====================================================================== *
 *
 * TWO SHAPES, AND THEY ARE NOT INTERCHANGEABLE.
 *
 *   MANUAL  (PRESSURE_OPS = 0) — tgen_pressure_start() / _stop(). The engine
 *     wraps the active set until something stops it, so the run has no natural
 *     end and the task counters are useless: req_counter and resp_counter are
 *     32-bit and wrap in ~10.7 s at 400 Mops/s. BSTAT is the only instrument
 *     that survives this window, which is why _stop() takes a tgen_bstat_t.
 *     The terminus is TGEN_STATUS_STOPPED, which is a SUCCESS for this shape.
 *
 *   FINITE  (PRESSURE_OPS > 0) — tgen_active_bw_run(). The engine stops on its
 *     own budget and reports the ordinary task result, so cycles / req / resp
 *     are all valid and the row is a normal bandwidth measurement over a
 *     bounded working set.
 *
 * THE DURATION CEILING IS DECLARED UP FRONT, NOT DISCOVERED AFTERWARDS.
 *
 * req_counter, resp_counter and task_cycle_counter are 32 bits. At the 400
 * Mops/s / 400 MHz structural ceiling they wrap at ~10.7 s, silently — a
 * wrapped counter is not distinguishable from a small one. TGEN_PRESSURE_MAX_MS
 * is half of that.
 *
 * So the duration is an ARGUMENT: tgen_pressure_cfg_t.max_ms, refused by
 * tgen_pressure_validate() — before the device is opened, let alone written —
 * if it is 0 or above TGEN_PRESSURE_MAX_MS. A caller who intends a 6 s window
 * finds out at validate time, not after spending 6 s of device time.
 * tgen_pressure_stop() then checks the elapsed run against THAT run's declared
 * ceiling, and blowing it is a HARD ERROR, not a warning: the numbers from such
 * a window are not a measurement. The finite shape uses the same field as its
 * completion deadline, and refuses up front any op budget that cannot fit in
 * it (see tgen_active_bw_run).
 *
 * A LEAKED STICKY REGISTER BREAKS THE *NEXT* EXPERIMENT, NOT THIS ONE.
 *
 * TGEN_MODE, TGEN_RATE and TGEN_PRESSURE_OPS are all sticky across tasks,
 * across a soft reset and across process exit, so a helper that returns
 * without clearing them leaves the footgun armed for whatever runs next —
 * including another process. Every function below goes through
 * tgen_pressure_disarm() on every return path that could have programmed them,
 * success or failure. tgen_pressure_stop() is also idempotent and safe to call
 * with no session open: that is the RECOVERY LEVER for a run whose owner died.
 *
 * AND THE MANUAL SHAPE GUARDS AGAINST ITS OWNER *DYING*, NOT ONLY RETURNING.
 *
 * tgen_pressure_start() is the one call in this API that outlives itself: it
 * returns with the generator still issuing. A return path that clears MODE[3]
 * is therefore only half the guarantee — a Ctrl-C, a sweeper's SIGTERM or a
 * segfault in the caller's own workload code between start and stop would
 * otherwise leave the device streaming forever with bit 3 set. So the start
 * installs an atexit hook AND handlers for the fatal signals, and the stop
 * removes them. See tgen_pressure_start() for exactly which signals and what
 * the handler does. tgen_active_bw_run() installs the same guard for the span
 * of its blocking wait: that shape does not outlive its call, but it does block
 * inside one for up to max_ms, and a signal arriving there is the same hole
 * through a shorter window.
 *
 * TGEN_STATUS_REFUSED IS A CONFIG ERROR, AND IT IS SAFE.
 *
 * The RTL decides a pressure refusal in CTL_IDLE and routes straight to the
 * response push, skipping CTL_START: no AR is issued, no BSTAT task launch is
 * counted, nothing is in flight. So a refusal is RETRYABLE after fixing the
 * config — no reset, no drain, no recovery ladder. Never treat it as a timeout
 * or a wedge. tgen_pressure_validate() exists so the common refusals never
 * reach the hardware at all.
 */

/* The largest duration ceiling a pressure run may declare. Derives from the
 * 32-bit wrap of req_counter / resp_counter / task_cycle_counter at ~10.7 s;
 * this is half of it. A run's OWN ceiling is tgen_pressure_cfg_t.max_ms and
 * may be anything in 1..this. */
#define TGEN_PRESSURE_MAX_MS   5000u

/* How long past a finite run's declared ceiling the completion wait will still
 * hold on. The ceiling bounds ISSUE time; the engine then drains whatever is
 * in flight, and the host's own poll adds a little. Half a second is far more
 * than either needs, and max_ms + this is still under the 10.7 s counter wrap
 * even at the maximum ceiling — so a run that consumes the margin is reported
 * as a timeout rather than silently producing wrapped counters. */
#define TGEN_PRESSURE_DRAIN_MS 500u

/* ACHIEVABLE ISSUE RATES, USED ONLY AS AN ADMISSION BOUND.
 *
 * tgen_active_bw_run() must decide, before it launches, whether an op budget
 * can finish inside the run's declared ceiling. The engine's STRUCTURAL
 * ceiling (TGEN_RATE_MAX_MOPS = 400, one op per PLD cycle) is the wrong number
 * for that: it is reached only by the non-allocating RdCurr hint, while
 * RdShared / RdOwn are clamped near a third of it by the DCOH's own allocation
 * path. Sizing the admission test on 400 is what made the previous
 * TGEN_PRESSURE_MAX_OPS unreachable in practice — an ordinary allocating
 * budget was accepted, ran ~8 s, hit the completion wait's abort, and got
 * reported to the operator as a possible hardware wedge, on a rig where a
 * needless reset ladder is itself a risk.
 *
 * EVIDENCE LEVEL: these two numbers are THIS PROJECT'S OWN MEASUREMENTS, not
 * documentation — doc/opened_issues/bandwidth/
 * source_located_curves.md (nc median 398.0 Mops/s over 59 duty-valid cells;
 * shared 127.1 / owned 126.4, taken here at 126 as the conservative floor).
 * They are used ONLY to refuse a budget that cannot finish. They are never
 * published, never compared against, and a refusal message quotes the assumed
 * rate so the assumption is visible when it is wrong. */
#define TGEN_PRESSURE_RATE_NC_MOPS     398.0
#define TGEN_PRESSURE_RATE_ALLOC_MOPS  126.0

/* The absolute op-budget cap: the most ops that could complete inside
 * TGEN_PRESSURE_MAX_MS even on the fastest hint. The BINDING check is the
 * rate-aware one in tgen_active_bw_run(), which uses the run's own max_ms and
 * the hint's own rate; this constant is the outer bound and the thing to quote
 * when talking about counter wrap. 5 s x 398 Mops/s. */
#define TGEN_PRESSURE_MAX_OPS  1990000000u

/**
 * tgen_pressure_cfg_t - one active set.
 *
 * The engine reads @base + i*@stride for i in [0, @n_addrs-1] and then wraps.
 * There is no separate base register: cfg_address IS the base, and the walk
 * resets to it every lap.
 *
 * @base:    active-set base PA. HOST-ATTACHED MEMORY ONLY — pressure refuses
 *           target_hdm, so there is no field for it and no way to ask.
 * @n_addrs: active-set size in lines. Goes to TGEN_TIMES, which in this mode
 *           is a SIZE, not a count.
 * @stride:  byte stride. Nonzero and a multiple of 64.
 * @hint4:   read hint only: TGEN_HINT_RD_NC / _RD_SHARED / _RD_OWNED. The
 *           direction, follow-up-read, target_hdm and d2h_bypass bits are all
 *           refused by the RTL in this mode, so this struct deliberately has
 *           no member for any of them.
 * @mops:    per-engine offered-load cap, 0 = unpaced. An UPPER BOUND, never a
 *           measurement — read the achieved rate from the BSTAT snapshot
 *           (tgen_bstat_mops). Above TGEN_RATE_MAX_MOPS the RTL clamps.
 * @max_ms:  THIS RUN'S DURATION CEILING, 1..TGEN_PRESSURE_MAX_MS. Required —
 *           0 is refused by tgen_pressure_validate(), so a zero-filled config
 *           fails loudly at validate time instead of inheriting a default
 *           nobody chose. For the manual shape it is what tgen_pressure_stop()
 *           judges the elapsed run against; for the finite shape it is the
 *           completion deadline and the budget-admission window. It is a
 *           CONTRACT, not a timer: nothing in the driver stops a manual run
 *           when it expires — only the caller's stop does. What it buys is that
 *           an out-of-contract window is refused before the device time is
 *           spent, rather than reported after.
 */
typedef struct {
    uint64_t base;
    uint32_t n_addrs;
    uint32_t stride;
    uint8_t  hint4;
    double   mops;
    uint32_t max_ms;
} tgen_pressure_cfg_t;

/**
 * tgen_pressure_validate - Host-side mirror of the RTL's pressure launch guard.
 *
 * @c:       the active set to check.
 * @mode:    the TGEN_MODE word that WILL be programmed, including
 *           TGEN_MODE_PRESSURE. Passed in rather than assumed so that a caller
 *           composing its own launch can pre-check the exact word it intends.
 * @why:     receives a specific, named reason on refusal. May be NULL.
 * @why_len: size of @why.
 *
 * PURE — no handle, no MMIO — so tests/unit can walk every row of the guard
 * table with no hardware, and a sweeper can reject a cell before it ever opens
 * the device.
 *
 * THE POINT IS THE MESSAGE. TGEN_STATUS_REFUSED is a single 3-bit code with no
 * field saying which term fired, and it arrives looking exactly like a hardware
 * fault. This function makes the caller read "stride 96 is not 64-byte
 * aligned" instead.
 *
 * It mirrors traffic_generator_pkg.sv:tgen_pressure_launch_bad() term for term,
 * with two documented differences:
 *
 *   - IT CANNOT CHECK global_running. The RTL also refuses a pressure launch
 *     while the unified trace is running (one beat per cycle, and pressure
 *     would flood the ring). That state lives in the CLST monitor, a sibling
 *     module; reaching it would make this function impure and this driver
 *     depend on its own layer. So it is the ONE refusal that can still surprise
 *     you at launch, and the launch paths below name it first when the hardware
 *     refuses a config this function passed.
 *
 *   - IT IS STRICTER ON @hint4. The RTL sees only what the driver packed, and
 *     the packer masks the hint to [3:0] — so a caller who sets 0x10 meaning
 *     "write" would get a silent read of hint 0 rather than a refusal. Those
 *     four bits are checked here by name for that reason.
 *
 * It also enforces host-only rules the RTL has no way to see (base alignment,
 * address-space wrap, a nonsense rate, and the run's declared duration ceiling
 * @max_ms). Each such message says HOST-ONLY, so a reader can tell a mirrored
 * refusal from an added one.
 *
 * Returns 0 when the launch would be accepted, -1 otherwise.
 */
int tgen_pressure_validate(const tgen_pressure_cfg_t *c, uint32_t mode,
                           char *why, size_t why_len);

/**
 * tgen_pressure_disarm - Clear the three sticky config registers and close any
 * open pressure session on @h.
 *
 * Writes TGEN_MODE = 0, TGEN_RATE = 0 (unpaced) and TGEN_PRESSURE_OPS = 0, in
 * that order — MODE first because it decides how the next launch is
 * INTERPRETED, so there is no instant at which a half-disarmed device could
 * accept a launch with the wrong meaning. The other two are inert once MODE[3]
 * is clear.
 *
 * IDEMPOTENT, and safe on a handle that never started a run. It is what every
 * pressure return path goes through, and it is exported so that a recovery
 * ladder does not have to re-type the register list. Three copies of that list
 * once existed here and all three named only two of the three registers, which
 * is exactly how a paced run's TGEN_RATE came to leak into every later task.
 * One list, one place.
 *
 * Never early-returns: a failed MODE write must not stop the other two being
 * attempted, because the failure modes are independent.
 *
 * Returns 0 when every write landed, -1 otherwise — and on -1 prints the
 * by-hand recovery (the BAR offsets to write 0 to), because a device left with
 * MODE[3] set breaks the NEXT process, not this one.
 */
int tgen_pressure_disarm(tgen_handle_t *h);

/**
 * tgen_pressure_start - Begin an open-ended pressure run on port 1.
 *
 * Validates, programs the config bank with PRESSURE_OPS = 0, pins TGEN_MODE to
 * TGEN_MODE_PRESSURE alone, arms BSTAT, and launches. Returns as soon as the
 * generator is running: THE DEVICE KEEPS ISSUING AFTER THIS CALL RETURNS. The
 * caller owns the run until tgen_pressure_stop(), and must stop it inside the
 * ceiling it declared in @c->max_ms.
 *
 * TGEN_MODE is PINNED, not OR-ed. Every other mode bit — SERIALIZE, FENCE_WRITES
 * and the retired bit 2 — is refused by the pressure guard, so
 * TGEN_MODE_PRESSURE alone is the only legal word and a leftover bit from
 * someone else's run could only get this launch refused. A leftover is logged
 * before it is pinned away.
 *
 * BSTAT is armed here, after the config and immediately before the launch,
 * because counting starts at the first task launch after arming — so the
 * window contains the pressure run and none of the host's MMIO ramp-up. If a
 * unified trace is also in use, START THE TRACE FIRST: a CLST global START
 * disarms BSTAT.
 *
 * A second start on a handle whose session is still open is refused outright
 * rather than orphaning the first run.
 *
 * IT INSTALLS AN OWNER-DEATH GUARD, AND THAT IS DELIBERATE LIBRARY BEHAVIOUR.
 *
 * Because the run outlives the call, a return-path guarantee cannot cover the
 * case that matters: the owner never returns. So this call registers, once per
 * process, an atexit() hook and handlers for SIGINT, SIGTERM, SIGHUP, SIGQUIT,
 * SIGSEGV, SIGBUS and SIGABRT. On any of them the handler writes TGEN_MODE = 0
 * and TGEN_PRESSURE_OPS = 0 straight to the mapped BAR — two volatile stores,
 * no libc, so it is async-signal-safe — then restores the previous disposition
 * and re-raises, leaving the process's exit status and any core dump exactly
 * as they would have been. tgen_pressure_stop() disarms the guard.
 *
 * A library that installs signal handlers is a surprise, and it is documented
 * here rather than hidden. The alternative is the failure that already cost
 * this project two nights: a device left issuing forever
 * with a sticky mode bit, which the next process inherits and which no software
 * reset clears.
 *
 * Returns 0 with the run in flight. On any failure returns -1 with all three
 * sticky registers already cleared and nothing running.
 */
int tgen_pressure_start(tgen_handle_t *h, const tgen_pressure_cfg_t *c);

/**
 * tgen_pressure_stop - End a pressure run and harvest its counters.
 *
 * @out: receives the BSTAT snapshot of the run (may be NULL to skip it).
 *
 * Order matters: THE SHUTTER FIRES BEFORE THE STOP. A stop drains in-flight
 * requests, and those cycles are not pressure — folding them into the window
 * would dilute every rate derived from it. So the snapshot covers the run and
 * stops at the moment the host decided to end it.
 *
 * Then STOP_BOTH, then tgen_pressure_disarm() clears all three sticky config
 * registers, then the completion is collected. TGEN_STATUS_STOPPED is the
 * EXPECTED terminus here and this function returns 0 for it — do not read the
 * raw tgen_wait_batch() return code, which is -1 on a stop by design.
 *
 * SAFE WITH NO SESSION OPEN. Calling it on a handle that never started one (or
 * whose starter died) performs the same stop-and-disarm and returns 0 if the
 * device comes back idle. That is the recovery lever for a leaked run.
 *
 * Returns 0 on a graceful stop within the ceiling THIS run declared in
 * tgen_pressure_cfg_t.max_ms. Returns -1 if the run overran it (the 32-bit task
 * counters may have wrapped, so the row is not publishable), if the snapshot or
 * the stop failed, or if the hardware reported anything other than
 * STOPPED/SUCCESS. @out is still filled whenever the snapshot itself succeeded,
 * so a failed row can be inspected.
 */
int tgen_pressure_stop(tgen_handle_t *h, tgen_bstat_t *out);

/**
 * tgen_active_bw_run - Run a bounded number of ops over an active set.
 *
 * @total_ops: the op budget, 1..TGEN_PRESSURE_MAX_OPS. Programmed into
 *             TGEN_PRESSURE_OPS. 0 is refused: that is manual pressure, and
 *             launching it from a call that then waits for a completion would
 *             hang for the wait timeout and leave the device running.
 * @out:       both ports' completion records (may be NULL).
 * @bstat:     receives the in-fabric counter snapshot (may be NULL to skip it).
 *
 * The finite shape: the engine stops itself, so this call blocks until the
 * batch completes and the ordinary task counters are all valid. Unlike manual
 * pressure it needs no stop and leaks nothing if the caller forgets one.
 *
 * THE BUDGET IS ADMITTED AGAINST THE HINT'S RATE, NOT THE ENGINE'S CEILING.
 * @c->max_ms is this run's contract AND its completion deadline, so a budget
 * that cannot finish inside it is refused before anything is launched. The
 * estimate uses TGEN_PRESSURE_RATE_NC_MOPS for RD_NC and
 * TGEN_PRESSURE_RATE_ALLOC_MOPS for RD_SHARED / RD_OWNED — the allocating
 * hints run at about a third of the engine's structural ceiling, so sizing the
 * test on 400 Mops/s accepted budgets that then timed out and were reported to
 * the operator as a possible wedge. @c->mops, when it is lower still, is used
 * instead. The refusal message quotes the assumed rate and the predicted
 * duration, so a wrong assumption is visible rather than mysterious.
 *
 * @total_ops IS AN ISSUE BUDGET, not a response budget. The RTL decrements it
 * at the request grant and then drains, so on a clean run req_counter and
 * resp_counter both land on exactly @total_ops — but on an error exit they
 * differ, and it is the ISSUE count the budget governed. (fpga_spec §4.12 says
 * "read responses"; the RTL is the authority and it counts issues.)
 *
 * A SATURATED CYCLE COUNTER MAKES THE ROW UNPUBLISHABLE. If the hardware sets
 * cycles_ovfl, the 32-bit cycle count saturated at 0xFFFFFFFF and every rate
 * derived from it is wrong by an unknown factor; this function returns -1 for
 * that case even though the batch itself succeeded. @out still carries the
 * flag and the raw counters.
 *
 * BSTAT IS ARMED INSIDE, AND IT HAS TO BE. This call soft-resets before it
 * programs anything, and traffic_generator_axi.sv folds
 * `ctl_state == CTL_IDLE && cmd_is_reset` into bstat_disarm_strobe — which
 * zeroes the counters and clears `armed`. So a caller who armed immediately
 * before this call would get an all-zero snapshot and a diagnostic naming two
 * causes that are not the real one. There is no window between the internal
 * reset and the launch that a caller could reach, which is why the arm lives
 * here and @bstat is an out-parameter.
 *
 * THE SNAPSHOT'S WINDOW IS SLIGHTLY LONGER THAN THE BATCH. BSTAT's `counting`
 * is cleared only by an arm or a disarm, so BAT_CYCLES keeps advancing from the
 * batch's completion until the shutter — which is one MMIO round trip later.
 * The shutter is taken as early as the completion allows, but on a short budget
 * that tail is not negligible: read the rate off BAT_BUSY_CYCLES (or the ST_*
 * residency buckets) rather than BAT_CYCLES when the batch is small.
 * tgen_bstat_mops() uses BAT_CYCLES, so on a short finite run it is a LOWER
 * bound.
 *
 * Returns 0 on TGEN_STATUS_SUCCESS with no overflow, -1 otherwise. All three
 * sticky config registers are cleared on every path.
 */
int tgen_active_bw_run(tgen_handle_t *h, const tgen_pressure_cfg_t *c,
                       uint32_t total_ops, tgen_batch_result_t *out,
                       tgen_bstat_t *bstat);

#endif /* __TRAFFIC_GENERATOR_H__ */
