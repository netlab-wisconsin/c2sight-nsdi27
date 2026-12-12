/*
* Traffic Generator Package
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 02/06/2026
* Description: Constants and types for traffic generator module
*
* All registers are 64-bit and 8-byte aligned. The host must use 64-bit
* (8-byte) MMIO accesses only; 32-bit sub-word accesses are not supported
* because the PCIe-to-AVMM bridge drives byteenable based on the sub-word
* position, which would mask out the data bits for 4-byte-offset accesses.
*/
package traffic_generator_pkg;
    import traffic_monitor_pkg::*;
    // ========================================================================
    // Address Map (within Traffic Generator space)
    // ========================================================================
    // Data Frame Registers (0x200 - 0x237) — all 64-bit
    localparam TGEN_ADDRESS_REG       = 22'h200;  // 64-bit: Start address
    localparam TGEN_PATTERN_REG       = 22'h208;  // 64-bit: Write pattern
    localparam TGEN_PATTERN_DELTA_REG = 22'h210;  // 64-bit: Pattern delta
    // Issue-mode bits (only low TGEN_MODE_WIDTH bits are RW; rest read as 0).
    //   [0] serialize_en     — gate every AR/AW so at most one request is
    //                          outstanding (req_counter == resp_counter).
    //                          Disables the IP's MSHR-level parallelism.
    //   [1] fence_writes_en  — after every committed write (B received),
    //                          inject one Write-Barrier extended op
    //                          (awuser[3:0]=4'b0011) before the next normal
    //                          write. Stalls the IP's AW pipeline between
    //                          ops. No effect on read tasks (no read-barrier
    //                          op exists on this IP).
    //   [3] pressure_wrap    — autonomous active-set pressure: read
    //                          base + i*stride and WRAP after TGEN_TIMES
    //                          entries instead of stopping. TGEN_TIMES is the
    //                          active-set SIZE, not an op count; the op count
    //                          is TGEN_PRESSURE_OPS (0 = run until stopped).
    //                          Read-only, host-attached, single active set —
    //                          every other combination is refused at launch,
    //                          see tgen_pressure_launch_bad().
    localparam TGEN_MODE_REG          = 22'h218;  // 64-bit: issue-mode config
    // Number of requests [31:0] for a normal task; in pressure_wrap mode this
    // is instead n_addrs, the SIZE of the active set that is walked and wrapped.
    localparam TGEN_TIMES_REG         = 22'h220;  // 64-bit: Number of requests [31:0]
    localparam TGEN_STRIDE_REG        = 22'h228;  // 64-bit: Address stride    [31:0]
    // TGEN_CACHE_HINT layout:
    //   [3:0]   phase-1 cache hint (forwarded to a{r,w}user[3:0])
    //   [4]     direction (0 = read, 1 = write)
    //   [5]     do_followup_rd
    //   [6]     target_hdm (forwarded to a{r,w}user[5]; required by
    //           IP user guide §2.2.2.4 when the PA is in the device HDM range)
    //   [7]     D2HReq control / device bias (forwarded to a{r,w}user[4]).
    //           0 = host bias (the historical hard-wired value), 1 = bypass
    //           the host and let the device resolve coherence locally.
    //           MEANINGFUL ONLY FOR HDM PAs, and the RTL does NOT prove that:
    //           the only bit-7 rule enforced in hardware is that pressure mode
    //           refuses it. The host owns the HDM-range proof and the
    //           post-run tgen_ext_flush_dev() that clears the device-bias
    //           residue before anything else touches the range.
    //   [11:8]  follow-up read hint (forwarded to aruser[3:0] in the read phase)
    localparam TGEN_CACHE_HINT_REG    = 22'h230;  // 64-bit: Cache hint        [11:0]

    // Issue-rate cap (offered load), [31:0] = a fixed-point token increment.
    //   rate = PLD_CLK * inc / 2^TGEN_RATE_FRAC_W  requests/s
    //   inc  = rate * 2^TGEN_RATE_FRAC_W / PLD_CLK
    // 0 disables pacing entirely (the engine is then bit-for-bit the unpaced
    // engine — see pace_off in traffic_generator_axi.sv). At 400 MHz one
    // token per cycle is inc = 2^24 = 400 Mops/s and the resolution is
    // 400e6/2^24 ≈ 23.8 ops/s. Values above two tokens per cycle are clamped
    // to two: that is 800 Mops/s, already both ports issuing every cycle.
    //
    // This is an ISSUE-side cap, not a completion-side gap: the counter is
    // charged when a request is presented, never when its response returns,
    // so outstanding-request parallelism is untouched and the mode stays
    // open-loop. It caps offered load and nothing else — the achieved rate is
    // whatever the fabric grants, always <= the cap, and must still be read
    // from the batch stats (OPS_ISSUED / BAT_CYCLES), never assumed equal to
    // the programmed value.
    localparam TGEN_RATE_REG          = 22'h238;  // 64-bit: issue-rate cap [31:0]

    // Command port (replicated-single-port plan §3). Writing a tgen_cmd_kind_e
    // to [2:0] enqueues that command with the CURRENT contents of the config
    // registers above as its payload. There is deliberately NO second config
    // bank: to run both ports you write the config regs, CONFIG_P1, rewrite the
    // config regs, CONFIG_P0, then START_BOTH.
    //
    // TGEN_DATA_FRAME_VALID still enqueues LAUNCH_LEGACY, so the pre-existing
    // "program regs, write 1, poll DONE" sequence is untouched.
    localparam TGEN_CMD_REG           = 22'h240;  // 64-bit: [2:0] command kind

    // Port-0 completion readback. Port 1 keeps the historical registers
    // (TGEN_LAST_TASK_DONE / TGEN_DBG_STATE / TGEN_DBG_COUNTERS /
    // TGEN_DBG_CURR_ADDR) so no existing host code moves.
    // TGEN_P0_STATUS layout matches TGEN_LAST_TASK_DONE:
    //   [2:0] status, [3] cycles_ovfl, [63:32] cycles
    localparam TGEN_P0_STATUS         = 22'h248;
    localparam TGEN_P0_COUNTERS       = 22'h250;  // [63:32] resp, [31:0] req
    localparam TGEN_P0_CURR_ADDR      = 22'h258;  // 64-bit allocation cursor

    // Pressure-mode op limit, [31:0]. Only read when TGEN_MODE[3] is set.
    //   0  = MANUAL pressure: the engine wraps the active set forever and
    //        exits only through STOP_BOTH / SOFT_RESET (terminus TASK_STOPPED)
    //        or an AXI error. Read the rate from the batch stats, not from the
    //        task counters.
    //   >0 = FINITE pressure: stop after exactly this many read responses and
    //        report the normal task cycle/counter result (TASK_SUCCESS).
    // 0x260 was chosen over reusing 0x238 because 0x238 is TGEN_RATE_REG, which
    // still applies to pressure as its offered-load cap.
    localparam TGEN_PRESSURE_OPS_REG  = 22'h260;  // 64-bit slot, [31:0] used

    // ========================================================================
    // Global AXI outstanding window (device_admission ds 2026-09-08 §2).
    //
    // THE THREE FREE SLOTS in this range, which is otherwise full at 0x2F8
    // (TGEN_BSTAT_VAL). 0x268/0x270/0x278 sit in the gap between
    // TGEN_PRESSURE_OPS_REG and TGEN_DATA_FRAME_VALID and read back 0 on every
    // pre-limiter bitstream, which is what makes the host's capability probe
    // safe: an image without the window answers the CAP read with 0 and the
    // driver refuses every non-zero N instead of silently running unbounded.
    //
    // N IS GLOBAL. One credit pool shared by both engines: with N = 1 and two
    // active ports there is ONE request in flight and the arbiter alternates.
    // There is deliberately no per-port register — a per-port run plotted on a
    // global axis is the easiest way to misread this experiment.
    //
    //   CTRL   [15:0] max_outstanding, 0 = limiter bypassed (legacy open loop)
    //   CAP    [15:0] "WN"  [23:16] version  [31:24] N width
    //          [39:32] credit_return_policy (0 = next_cycle)
    //   STATUS [15:0] live O  [31:16] live R  [47:32] interval max O
    //          [48] sticky underflow  [49] drained
    //
    // STATUS IS ARCHITECTURALLY VALID ONLY WHEN DRAINED. The three fields are
    // free-running axi_clk counters read from the AVMM domain without a
    // shutter, so a read taken mid-stream can tear across the field
    // boundaries. The driver reads it exactly where it matters — before
    // changing N, i.e. when the generator is stopped — and every figure takes
    // its occupancy from BSTAT, which does have a shutter.
    localparam TGEN_WINDOW_CTRL_REG   = 22'h268;
    localparam TGEN_WINDOW_CAP_REG    = 22'h270;
    localparam TGEN_WINDOW_STATUS_REG = 22'h278;

    localparam int TGEN_WINDOW_VERSION = 1;
    localparam int TGEN_WINDOW_N_W     = 12;   // 4095 max, well past the 2048 rung
    // 0 = next_cycle: a completion frees its slot for a grant on the FOLLOWING
    // cycle. Recorded in the manifest because at N = 1 that bubble is a
    // visible part of the measured rate and must not be read as device latency.
    localparam int TGEN_WINDOW_CREDIT_RETURN_NEXT_CYCLE = 0;

    localparam logic [63:0] TGEN_WINDOW_CAP_VALUE =
        {24'h0, 8'(TGEN_WINDOW_CREDIT_RETURN_NEXT_CYCLE),
         8'(TGEN_WINDOW_N_W), 8'(TGEN_WINDOW_VERSION), 16'h574E /*"WN"*/};

    function automatic logic [63:0] tgen_window_status_pack(
            input logic [15:0] o, input logic [15:0] r,
            input logic [15:0] imax, input logic underflow,
            input logic drained);
        return {14'h0, drained, underflow, imax, r, o};
    endfunction

    // Control Registers (0x280 - 0x2A7) — all 64-bit
    localparam TGEN_DATA_FRAME_VALID  = 22'h280;  // 1-bit: Host sets to start
    localparam TGEN_DEVICE_READY      = 22'h288;  // 1-bit: Device ready status
    // TGEN_LAST_TASK_DONE layout: [2:0] status, [3] cycles_ovfl, [63:32] last_task_cycles (PLD-clock domain)
    localparam TGEN_LAST_TASK_DONE    = 22'h290;
    localparam TGEN_TASK_DONE_ACK     = 22'h298;  // 1-bit: Host acks task completion

    // Debug Registers (0x2A0 - 0x2B8) — Read Only, all 64-bit
    // TGEN_DBG_STATE:     [63:32] current_id (zero-padded), [5:4] error_resp, [3] is_write_task, [2:0] task_state
    // TGEN_DBG_COUNTERS:  [63:32] resp_counter, [31:0] req_counter
    // TGEN_DBG_CURR_ADDR: current_addr (64-bit)
    // TGEN_DBG_AXI_CHAN:  [35:32] rvalid/rready/arvalid/arready, [5:0] bvalid/bready/wvalid/wready/awvalid/awready
    localparam TGEN_DBG_STATE     = 22'h2A0;
    localparam TGEN_DBG_COUNTERS  = 22'h2A8;
    localparam TGEN_DBG_CURR_ADDR = 22'h2B0;
    localparam TGEN_DBG_AXI_CHAN  = 22'h2B8;

    // Soft Reset (0x2C0) — Read/Write, self-clearing after one cycle
    // Host writes 1 to reset task FSM, counters, and control flags; config regs are preserved.
    // AXI in-flight responses will still arrive; poll TGEN_DBG_AXI_CHAN until
    // bvalid and rvalid are both 0 before re-launching a task.
    localparam TGEN_SOFT_RESET    = 22'h2C0;

    // MSHR Configuration
    localparam MSHR_DEPTH      = 8;
    localparam MSHR_DEPTH_W    = $clog2(MSHR_DEPTH);

    // ------------------------------------------------------------------------
    // Issue-rate pacer sizing (TGEN_RATE_REG). PER ENGINE — each engine drives
    // ONE AXI port, so its ceiling is one token per cycle = 400 Mops/s, and an
    // aggregate 0-800 Mops/s comes from splitting a total across the two
    // engines (replicated-single-port plan §1), not from a shared bucket.
    //
    // Bucket depth is TWO tokens and the update order is SPEND, add, clamp.
    // Both are load-bearing: a port spends at most 1 token per cycle, so the
    // residue after a spend is < 1 token and the next increment is <= 1 token,
    // which is exactly 2. Clamping the sum BEFORE subtracting would discard
    // supply the port had already earned and the achieved rate would land below
    // the programmed cap — measured on the superseded shared bucket, where a
    // 1.5-token/cycle cap delivered 1.0.
    //
    // Consequence for the guarantee: a lull refills 2 tokens, so over any
    // window T one engine's issue count is bounded by rate*T + 2. That is the
    // sense in which the cap is hard.
    // ------------------------------------------------------------------------
    localparam int TGEN_RATE_FRAC_W = 24;
    localparam int TGEN_RATE_ACC_W  = TGEN_RATE_FRAC_W + 2;   // fits 2 tokens
    localparam int TGEN_RATE_SUM_W  = TGEN_RATE_ACC_W + 1;    // fits CAP + INC_MAX
    localparam logic [TGEN_RATE_ACC_W-1:0] TGEN_RATE_TOKEN =
        {{(TGEN_RATE_ACC_W-TGEN_RATE_FRAC_W-1){1'b0}},
         1'b1, {TGEN_RATE_FRAC_W{1'b0}}};                     // 2^FRAC_W
    // One op per cycle is this engine's structural ceiling; a larger increment
    // could only widen the adder, so the config latch saturates here.
    localparam logic [TGEN_RATE_ACC_W-1:0] TGEN_RATE_INC_MAX = TGEN_RATE_TOKEN;
    localparam logic [TGEN_RATE_ACC_W-1:0] TGEN_RATE_CAP =
        TGEN_RATE_TOKEN << 1;                                 // 2 tokens

    // Issue-mode bit indices (TGEN_MODE_REG layout)
    localparam int TGEN_MODE_WIDTH         = 4;     // host-visible width
    localparam int TGEN_MODE_SERIALIZE_BIT = 0;
    localparam int TGEN_MODE_FENCE_WR_BIT  = 1;
    //   [2] RETIRED. Was dual_port_en, which enabled a shared index allocator
    //       inside one issuer. Superseded by two independent engines driven by
    //       TGEN_CMD (replicated-single-port plan §8): a port is now used by
    //       CONFIGuring it and STARTing, never by a mode bit. The index is left
    //       reserved rather than reused so an old host binary writing it is
    //       inert instead of selecting something else. Pressure mode REFUSES a
    //       launch that sets it, so the bit cannot quietly acquire a second
    //       meaning by being ignored in the new mode.
    localparam int TGEN_MODE_RETIRED_BIT   = 2;
    localparam int TGEN_MODE_PRESSURE_BIT  = 3;

    // Cache-hint encoding for the extended ops (awuser[3:0]).
    // See fpga_spec.md §4.5 "Extended operations". Hand-synced with
    // include/device/traffic_generator.h:134-137 — the dual-port guard needs
    // the range bounds BY NAME, so the EXT range must not be encoded twice in
    // two forms across the pkg/host pair.
    localparam logic [3:0] TGEN_HINT_EXT_BARRIER    = 4'b0011;
    localparam logic [3:0] TGEN_HINT_EXT_FLUSH_LINE = 4'h4;
    localparam logic [3:0] TGEN_HINT_EXT_FLUSH_HOST = 4'h5;
    localparam logic [3:0] TGEN_HINT_EXT_FLUSH_DEV  = 4'h6;

    // Task Status Values
    localparam [2:0] TASK_INVALID  = 3'b000;  // No task or in progress
    localparam [2:0] TASK_SUCCESS  = 3'b001;  // Task completed successfully
    // Error codes: {bresp/rresp[1:0], 1'b1}
    // bit[2:1] = error response code, bit[0] = 1
    // 3'b101 = SLVERR (2'b10), 3'b111 = DECERR (2'b11)
    localparam [2:0] TASK_REFUSED = 3'b011;  // command refused; bresp 2'b01
                                             // (EXOKAY) never occurs, so
                                             // {2'b01,1'b1} is unambiguous
    // Graceful STOP_BOTH terminus. Safe encoding: every error status is
    // {resp,1'b1} and therefore odd, and TASK_INVALID is 0, so 3'b010 is the
    // only even non-zero value that cannot collide.
    localparam [2:0] TASK_STOPPED = 3'b010;

    // MSHR Entry Structure
    typedef struct packed {
        logic       valid;
        logic [11:0] id;
    } mshr_entry_t;

    typedef enum logic [2:0] {
        TASK_IDLE,
        TASK_EXEC_REQ,    // Issuing requests
        TASK_WAIT_RESP,   // Waiting for all responses
        TASK_DONE,        // Task complete
        TASK_ERROR        // Error occurred
    } task_state_t;

    // ========================================================================
    // Walker — device-side (CHA x set) address generator.
    // doc/specs/2026-08-22-device-cha-set-walker-ds.zh.md §4 (registers) and
    // §5 (microarchitecture).
    //
    // A counter drives a constant AND-XOR tree, so every address the engine
    // emits is  BASE ^ XOR_{j < m, code[j]} K_j  — the affine subspace the
    // HOST solved for on GF(2) from its measured slice map. The RTL knows
    // nothing about slice hashing or set indices: it is handed BASE and up to
    // 16 basis masks and enumerates their span. Change the target structure
    // (SF -> LLC -> HitMe) and only the host's masks change.
    //
    // Two banks, one per port, in a NEW AVMM range 0x400-0x5FF routed to the
    // same tgen slave (the 0x200-0x2FF range is full at 0x2F8, and 0x300-0x3FF
    // is hdm_monitor). bank p = 0x400 + 0x100*p, with p as in CONFIG_Pp.
    //
    // TWO different CDC paths, deliberately (spec D2):
    //   BASE + 16 BASIS  cross CSR->AXI as a QUASI-STATIC bus, latched by the
    //                    engine on cfg_load. 1.1 kbit does not fit in the
    //                    384-bit command FIFO.
    //   CTRL (9 bit)     rides the command packet (tgen_cfg_t.walk), so it is
    //                    snapshotted at enqueue exactly like MODE/RATE and two
    //                    ports can carry different walk configs.
    //
    // This block sits BEFORE the CDC packet types because tgen_cfg_t embeds
    // tgen_walk_cfg_t and tgen_cfg_launch_bad() calls the guard below;
    // SystemVerilog requires both to be declared first.
    // ========================================================================
    localparam TGEN_WALK_BANK0       = 22'h400;
    localparam TGEN_WALK_BANK_STRIDE = 22'h100;
    localparam [7:0] TGEN_WALK_OFF_BASE    = 8'h00;
    localparam [7:0] TGEN_WALK_OFF_BASIS0  = 8'h08;   // + 8*j, j < NBASIS
    localparam [7:0] TGEN_WALK_OFF_CTRL    = 8'h88;
    localparam [7:0] TGEN_WALK_OFF_STEP    = 8'h90;
    localparam [7:0] TGEN_WALK_OFF_STATUS  = 8'h98;
    localparam [7:0] TGEN_WALK_OFF_ADDR_RB = 8'hA0;
    localparam [7:0] TGEN_WALK_OFF_ACC     = 8'hA8;
    localparam [7:0] TGEN_WALK_OFF_ID      = 8'hB0;

    // ========================================================================
    // Partial write (WSTRB) — doc/specs/2026-09-10-partial-write-paths-lat-bw-ds.zh.md
    //
    // The engine used to tie axi_wstrb to all-ones, so the only write opcodes it
    // could ever produce were the FULL-LINE pair (WOWrInvF for nc, ItoMWr for
    // nc_push). A strobe with any byte deasserted is what makes the IP emit the
    // PARTIAL pair instead — WOWrInv and WrInv (IP User Guide §2.2.2.1) — and
    // those are two paths this project has never measured.
    //
    // WHY IT IS A QUASI-STATIC PER-PORT BANK AND NOT A COMMAND-PACKET FIELD.
    // tgen_cmd_t is already 348 bit and the dcfifo is generated 384 bit wide;
    // a 64-bit strobe does not fit. So the strobe takes the SAME route as the
    // walker's BASE/BASIS: a CSR-domain register presented to the AXI domain as
    // a stable bus and sampled by the engine on cfg_load. The host contract is
    // therefore identical — write the bank, THEN CONFIG/LAUNCH; a bank write
    // after CONFIG arms the NEXT task, not the one in flight.
    //
    // It lives in the reserved tail of the existing per-port bank
    // (0x400 + 0x100*p, offsets 0xB8-0xFF), which the CSR read path answers
    // with 0 on every image built before this. That zero IS the capability
    // probe: an old bitstream reports no "PW" magic and the driver refuses the
    // request instead of silently issuing a full-line write under a partial
    // op name.
    //
    // RESET IS ALL-ONES, and the host maps its own "0" to all-ones, so a
    // zero-initialised config is byte-for-byte the legacy full-line task. That
    // is the same polarity trick as walk.en == 0, for the same reason: this
    // register is sticky, and a partial mask left behind by one process must
    // not turn the next process's full-line write into a partial one.
    // ========================================================================
    localparam [7:0] TGEN_PW_OFF_WSTRB   = 8'hB8;  // RW, sticky; reset all-ones
    localparam [7:0] TGEN_PW_OFF_WITNESS = 8'hC0;  // RO, last non-barrier WSTRB
    localparam [7:0] TGEN_PW_OFF_ID      = 8'hC8;  // RO, capability header
    localparam [7:0] TGEN_PW_OFF_PBEATS  = 8'hD0;  // RO, partial W-beat count

    localparam int TGEN_PW_VERSION  = 1;
    localparam int TGEN_PW_PBEATS_W = 48;   // ~8 days at 400 MHz, one beat/cycle

    // [15:0] "PW"  [23:16] version  [31:24] witness present
    localparam logic [63:0] TGEN_PW_ID_VALUE =
        {32'h0, 8'd1 /*witness*/, 8'(TGEN_PW_VERSION), 16'h5057 /*"PW"*/};

    localparam logic [63:0] TGEN_WSTRB_FULL = {64{1'b1}};

    // Quasi-static CSR -> engine, and engine -> CSR. Both cross unsynchronized
    // and are valid by protocol only while the port is quiescent, exactly like
    // tgen_walk_bank_t / tgen_walk_rb_t.
    typedef struct packed {
        logic [63:0] wstrb;
    } tgen_pw_bank_t;

    typedef struct packed {
        logic [63:0]                 witness;  // last non-barrier W strobe
        logic [TGEN_PW_PBEATS_W-1:0] pbeats;   // strobe != all-ones, cumulative
    } tgen_pw_rb_t;

    // A write task with an empty strobe would put a W beat on the wire that
    // updates nothing. The protocol permits it; this experiment does not
    // (ds §3.1), and a silently-accepted zero mask would look like a working
    // partial write with a suspiciously good number. Pure extension: a read
    // task has cache_hint[4] == 0, and every full-line write has wstrb != 0.
    function automatic logic tgen_pw_launch_bad(input logic [11:0] cache_hint,
                                                input logic [63:0] wstrb);
        return cache_hint[4] && (wstrb == 64'h0);
    endfunction

    localparam int TGEN_WALK_NBASIS = 16;
    localparam int TGEN_WALK_KLO    = 6;      // line offset is not walkable
    localparam int TGEN_WALK_KHI    = 51;     // matches tgen_evt_t.addr[51:6]
    localparam int TGEN_WALK_KW     = TGEN_WALK_KHI - TGEN_WALK_KLO + 1;   // 46
    localparam int TGEN_WALK_CNT_W  = 24;
    localparam int TGEN_WALK_CODE_W = 16;     // the tree sees code[m-1:0], m <= 16

    // Capability register (spec D7). A bitstream without the walker decodes
    // 0x400 as SLAVE_NONE: writes are silently dropped and reads return 0, so
    // the host MUST read this before it trusts anything else in the bank.
    //   [15:0] "WK"  [23:16] version  [31:24] NBASIS
    //   [39:32] KLO  [47:40] KHI      [55:48] CNT_W
    localparam logic [63:0] TGEN_WALK_ID_VALUE =
        {8'h0, 8'(TGEN_WALK_CNT_W), 8'(TGEN_WALK_KHI), 8'(TGEN_WALK_KLO),
         8'(TGEN_WALK_NBASIS), 8'd1 /*version*/, 16'h574B /*"WK"*/};

    typedef enum logic [1:0] {
        TGEN_WALK_ISSUE       = 2'd0,   // real AXI traffic
        TGEN_WALK_SHADOW_STEP = 2'd1,   // no AXI; one address per STEP write
        TGEN_WALK_SHADOW_FREE = 2'd2,   // no AXI; one address per cycle
        TGEN_WALK_RESERVED    = 2'd3    // refused at launch
    } tgen_walk_mode_e;

    // Field order is MSB-first, so the struct's own bit layout IS
    // TGEN_WALK_CTRL[8:0] and tgen_walk_ctrl_pack() is a zero-extension. The
    // spec lists the fields LSB-first for readability; only the bit positions
    // in the comments are normative, and these match them.
    typedef struct packed {             // TGEN_WALK_CTRL[8:0], rides tgen_cfg_t
        logic [4:0] m;                  // [8:4]
        logic [1:0] run_mode;           // [3:2]
        logic       gray;               // [1]
        logic       en;                 // [0]
    } tgen_walk_cfg_t;

    typedef struct packed {             // quasi-static CSR -> engine
        logic [63:0]                                   base;
        logic [TGEN_WALK_NBASIS-1:0][TGEN_WALK_KW-1:0] basis;
    } tgen_walk_bank_t;

    typedef struct packed {             // quasi-static engine -> CSR
        logic [TGEN_WALK_CNT_W-1:0] cnt;     // addresses consumed since start
        tgen_walk_cfg_t             cfg;     // the LATCHED view of CTRL
        logic [63:0]                addr_rb; // last consumed address
        logic [63:0]                acc;     // rotl1-xor digest
    } tgen_walk_rb_t;

    function automatic logic [63:0] tgen_walk_ctrl_pack(input tgen_walk_cfg_t c);
        return {55'h0, c.m, c.run_mode, c.gray, c.en};
    endfunction
    function automatic tgen_walk_cfg_t tgen_walk_ctrl_unpack(input logic [63:0] v);
        tgen_walk_cfg_t c;
        c.en = v[0]; c.gray = v[1]; c.run_mode = v[3:2]; c.m = v[8:4];
        return c;
    endfunction
    function automatic logic [63:0] tgen_walk_status_pack(input tgen_walk_rb_t r);
        return {31'h0, r.cfg.m, r.cfg.run_mode, r.cfg.gray, r.cfg.en, r.cnt};
    endfunction

    // The datapath. addr(code) = base ^ XOR_{j<m, code[j]} basis[j], on PA[51:6]
    // only: the line offset [5:0] and the bits above the trace's address field
    // come straight from base. Every output bit is an AND-XOR of at most 16
    // product terms plus base[bit]; `j < m` is a LATCHED constant, so it
    // synthesizes to a constant mux net, not a comparator per term.
    function automatic logic [63:0] tgen_walk_tree(
            input logic [63:0]                                   base,
            input logic [TGEN_WALK_NBASIS-1:0][TGEN_WALK_KW-1:0] basis,
            input logic [4:0]                                    m,
            input logic [TGEN_WALK_CODE_W-1:0]                   code);
        logic [TGEN_WALK_KW-1:0] x;
        x = base[TGEN_WALK_KHI:TGEN_WALK_KLO];
        for (int j = 0; j < TGEN_WALK_NBASIS; j++)
            if (code[j] && (j < int'(m))) x = x ^ basis[j];
        return {base[63:TGEN_WALK_KHI+1], x, base[TGEN_WALK_KLO-1:0]};
    endfunction

    // code(i) = gray ? i ^ (i >> 1) : i. Only the low m bits reach the tree,
    // so i >= 2^m walks the family again (reflected Gray for gray = 1) — that
    // is what makes TIMES > 2^m a legal way to hammer a family several times.
    function automatic logic [TGEN_WALK_CODE_W-1:0] tgen_walk_code(
            input logic [TGEN_WALK_CNT_W-1:0] i, input logic gray);
        logic [TGEN_WALK_CNT_W-1:0] c;
        c = gray ? (i ^ (i >> 1)) : i;
        return c[TGEN_WALK_CODE_W-1:0];
    endfunction

    // ------------------------------------------------------------------------
    // Walker launch guard (spec §4.5). Like tgen_pressure_launch_bad() this is
    // a PURE EXTENSION: it returns 0 for every walk.en == 0 launch, so the
    // legacy ABI cannot see it. Each row is a config where the address stream
    // or the completion path would not mean what the caller asked for:
    // a follow-up read re-reads cfg_address, which is NOT in the family; a
    // shadow run issues no AXI so a manual-pressure shadow never terminates
    // and a fenced shadow waits for a B response that can never arrive.
    // ------------------------------------------------------------------------
    function automatic logic tgen_walk_launch_bad_s(
            input tgen_walk_cfg_t             walk,
            input logic [11:0]                cache_hint,
            input logic [TGEN_MODE_WIDTH-1:0] mode,
            input logic [31:0]                pressure_ops);
        if (!walk.en) return 1'b0;
        return (walk.m > 5'd16)                               // 16 basis regs
            || (walk.run_mode == TGEN_WALK_RESERVED)          // reserved value
            || cache_hint[5]                                  // follow-up read leaves the family
            || (walk.run_mode != TGEN_WALK_ISSUE &&
                mode[TGEN_MODE_PRESSURE_BIT] && pressure_ops == 32'd0)
            || (walk.run_mode != TGEN_WALK_ISSUE &&
                mode[TGEN_MODE_FENCE_WR_BIT]);
    endfunction

    // ========================================================================
    // CDC Packet Types
    // ========================================================================
    // The traffic generator is split into a CSR module (clocked by the AVMM
    // clock, ip2csr_avmm_clk) and an AXI module (clocked by the CXL IP PLD
    // clock, ip2hdm_clk). The two halves exchange tgen_cmd_t / tgen_rsp_t
    // packets through two dcfifo instances; see TODO.md and traffic_generator.sv
    // for the architectural rationale.

    // ---- command kinds (replicated-single-port plan §3) --------------------
    // EVERY host action reaches the AXI domain as one of these, through the one
    // command FIFO. That is what makes a two-port start atomic: the CSR side
    // never drives a per-port enable, it enqueues START_BOTH and the AXI-domain
    // controller produces both engines' start pulses on ONE axi_clk edge
    // (plan §2).
    //
    //   LAUNCH_LEGACY  config port 1 from the packet AND start port 1 alone.
    //                  This is the pre-2026-08-12 ABI: write the config regs,
    //                  write TGEN_DATA_FRAME_VALID, poll TGEN_LAST_TASK_DONE.
    //                  Every existing host tool uses this path; do not change
    //                  its semantics.
    //   CONFIG_P1/P0   latch the packet as that port's pending config, and mark
    //                  the port enabled for the next START_BOTH. No issue.
    //   START_BOTH     start every enabled port on one edge.
    //   STOP_BOTH      graceful: stop issuing, keep rready/bready, drain.
    //   RESET_BOTH     recovery: clear task state, PRESERVE the ID allocators.
    typedef enum logic [2:0] {
        TGEN_CMD_LAUNCH_LEGACY = 3'd0,
        TGEN_CMD_CONFIG_P1     = 3'd1,
        TGEN_CMD_CONFIG_P0     = 3'd2,
        TGEN_CMD_START_BOTH    = 3'd3,
        TGEN_CMD_STOP_BOTH     = 3'd4,
        TGEN_CMD_RESET_BOTH    = 3'd5
    } tgen_cmd_kind_e;

    // Per-engine configuration. One of these is latched per port; both engines
    // are otherwise completely independent (no shared cursor, no shared count).
    typedef struct packed {
        // Walker CTRL rides here (spec D2/§4.4) because the 1.1 kbit bank is
        // far too wide for the command FIFO but the 9 control bits must be
        // snapshotted at enqueue like MODE/RATE — that is what lets CONFIG_P1
        // and CONFIG_P0 carry DIFFERENT walk configs out of one register bank.
        // Placed at the TOP so every legacy field keeps its bit position.
        tgen_walk_cfg_t             walk;  // NEW: see TGEN_WALK_CTRL
        logic [TGEN_MODE_WIDTH-1:0] mode;  // issue-mode bits, see TGEN_MODE_REG
        logic [31:0] pressure_ops;         // see TGEN_PRESSURE_OPS_REG
        logic [31:0] rate_inc;             // per-port cap, see TGEN_RATE_REG
        logic [11:0] cache_hint;
        logic [31:0] stride;
        logic [31:0] times;
        logic [63:0] pattern_delta;
        logic [63:0] pattern;
        logic [63:0] address;
    } tgen_cfg_t;

    // ------------------------------------------------------------------------
    // Pressure-mode launch guard (merged device-bias/pressure plan §8).
    //
    // V0 pressure is READ-ONLY, HOST-ATTACHED, single-active-set wrap. Anything
    // else is refused at launch with TASK_REFUSED rather than being silently
    // reinterpreted, because every refused combination is one where the address
    // stream or the coherence intent would not mean what the caller thinks:
    // a wrapping WRITE stream would rewrite the same lines forever, an HDM or
    // device-bias target is a different experiment with a different safety
    // proof, and an unaligned stride would straddle cache lines so the "active
    // set" would not be n_addrs lines at all.
    //
    // The guard is evaluated in the AXI-domain controller BEFORE any CTL_START
    // pulse, so a refused pressure launch issues no AR and does not advance the
    // bstat task-launch counter.
    //
    // Returns 0 for every non-pressure launch: this must stay a pure extension,
    // invisible to the legacy ABI.
    // ------------------------------------------------------------------------
    function automatic logic tgen_pressure_launch_bad(
            input logic [TGEN_MODE_WIDTH-1:0] mode,
            input logic [11:0]                cache_hint,
            input logic [31:0]                times,
            input logic [31:0]                stride,
            input logic                       global_running);
        if (!mode[TGEN_MODE_PRESSURE_BIT]) return 1'b0;
        return (times  == 32'd0)                       // empty active set
            || (stride == 32'd0)                       // one-line hammer
            || (stride[5:0] != 6'd0)                   // line granularity only
            || cache_hint[4]                           // writes are not V0
            || cache_hint[5]                           // follow-up read
            || cache_hint[6]                           // HDM target is not V0
            || cache_hint[7]                           // device bias is HDM-only
            || (cache_hint[3:0] > 4'd2)                // RdCurr/RdShared/RdOwn
            || mode[TGEN_MODE_SERIALIZE_BIT]           // needs open-loop overlap
            || mode[TGEN_MODE_FENCE_WR_BIT]            // write-only mode
            || mode[TGEN_MODE_RETIRED_BIT]             // keep the retired bit inert
            || global_running;                         // trace ring cannot absorb it
    endfunction

    function automatic logic tgen_cfg_launch_bad(input tgen_cfg_t cfg,
                                                 input logic global_running);
        return tgen_pressure_launch_bad(cfg.mode, cfg.cache_hint, cfg.times,
                                        cfg.stride, global_running)
            || tgen_walk_launch_bad_s(cfg.walk, cfg.cache_hint, cfg.mode,
                                      cfg.pressure_ops);
    endfunction

    // CSR → AXI command packet: a kind plus the config payload the kind needs.
    // START/STOP/RESET ignore cfg.
    typedef struct packed {
        logic [2:0] kind;                  // tgen_cmd_kind_e
        tgen_cfg_t  cfg;
    } tgen_cmd_t;
    localparam int TGEN_CMD_WIDTH = $bits(tgen_cmd_t);

    // Per-port completion record. Both ports' records ride in every response,
    // so a bandwidth run reads one packet and gets both engines' truth.
    typedef struct packed {
        logic [2:0]  status;            // SUCCESS / STOPPED / {bresp,1'b1}
        logic [2:0]  task_state;        // snapshot at push time
        logic [1:0]  error_resp;
        logic        is_write_task;
        logic        cycles_ovfl;
        logic [31:0] cycles;
        logic [31:0] req_counter;
        logic [31:0] resp_counter;
        logic [11:0] current_id;
        logic [63:0] current_addr;
    } tgen_port_rsp_t;

    // AXI → CSR completion / status packet. Pushed once per completed global
    // action (START_BOTH reaching terminal on every enabled port, STOP_BOTH
    // drained, a refusal) and once per processed reset command.
    typedef struct packed {
        logic           is_reset_done;
        logic [2:0]     status;         // aggregate; see tgen_agg_status()
        tgen_port_rsp_t p1;
        tgen_port_rsp_t p0;
    } tgen_rsp_t;
    localparam int TGEN_RSP_WIDTH = $bits(tgen_rsp_t);

    // Aggregate rule, in one place because the CSR shadow and the host mirror
    // must not each invent their own: any error wins, then a refusal, then a
    // stop, then success. A disabled port reports TASK_INVALID and is ignored.
    function automatic logic [2:0] tgen_agg_status(input logic [2:0] a,
                                                   input logic [2:0] b);
        if (a[0] && a != TASK_SUCCESS && a != TASK_REFUSED) return a;  // error
        if (b[0] && b != TASK_SUCCESS && b != TASK_REFUSED) return b;
        if (a == TASK_REFUSED || b == TASK_REFUSED)         return TASK_REFUSED;
        if (a == TASK_STOPPED || b == TASK_STOPPED)         return TASK_STOPPED;
        if (a == TASK_SUCCESS || b == TASK_SUCCESS)         return TASK_SUCCESS;
        return TASK_INVALID;
    endfunction

    // dcfifo.ip is generated 384-bit wide × 4 deep; both cmd and rsp packets
    // are zero-padded up to this width before being written.
    localparam int TGEN_FIFO_WIDTH = 384;

    // ========================================================================
    // Unified-trace self-report frame (TGEN trace ring).
    //
    // The traffic generator self-reports two beats per device op — issue (AR/AW
    // accepted) and complete (R last / B) — each stamped from the shared 48-bit
    // timer exported by clst_monitor. The host reads this frame back at
    // TGEN_TRACE_* and merges it with the CLST and HDM streams by timestamp.
    // Hand-synced with include/traffic_generator.h tgen_evt_t (no codegen): the
    // pack functions below MUST be the exact inverse of tgen_trace_decode().
    // ========================================================================
    localparam TGEN_TRACE_STATUS    = 22'h2C8; // [RO] [2:0]state,[8]beat_valid,[63:32]seq
    localparam TGEN_TRACE_DATA_LO   = 22'h2D0; // [RO] tgen_evt_t V[63:0]
    localparam TGEN_TRACE_DATA_HI   = 22'h2D8; // [RO] {ts[47:0], 12'h0, V[67:64]}
    localparam TGEN_TRACE_BEAT_DONE = 22'h2E0; // [WO] write 1 to pop

    // ========================================================================
    // Batch-stats counter file (doc/specs/2026-08-07-tgen-batch-stats-rtl-spec.md;
    // per-port channel banks per 2026-08-10-tgen-dual-port-issue-rtl-spec.md §10).
    // Readout is indirect: write SEL, read VAL. VAL serves the SHUTTER-latched
    // shadow bank, never the live counters.
    //   TGEN_BSTAT_CTRL  write: bit0 = CLEAR_ARM strobe, bit1 = SHUTTER strobe
    //                    read:  [7:0] snapshot seq, [8] snapshot_pending
    //   TGEN_BSTAT_SEL   RW [5:0] counter index (54 used of 64; 45-53 are
    //                    the window limiter's and read 0 on an image without it)
    //   TGEN_BSTAT_VAL   RO 64-bit shadow[SEL]
    // ========================================================================
    localparam TGEN_BSTAT_CTRL = 22'h2E8;
    localparam TGEN_BSTAT_SEL  = 22'h2F0;
    localparam TGEN_BSTAT_VAL  = 22'h2F8;

    // Counter indices. 0-28 match the batch-stats spec §3 order exactly (the
    // 5-19 channel bank is PORT 1 = aximm1); 29-43 append the PORT 0 = aximm0
    // channel bank in the same order. Channel bank order, base+0..base+14:
    //   ar_valid ar_stall ar_fire  aw_valid aw_stall aw_fire
    //   w_valid  w_stall  w_fire   r_valid  r_stall  r_fire
    //   b_valid  b_stall  b_fire
    localparam int TGEN_BSTAT_N          = 54;
    localparam int BSTAT_BAT_CYCLES      = 0;
    localparam int BSTAT_BAT_BUSY_CYCLES = 1;
    localparam int BSTAT_BAT_TASKS_DONE  = 2;
    localparam int BSTAT_BAT_OPS_ISSUED  = 3;
    localparam int BSTAT_BAT_OPS_DONE    = 4;
    localparam int BSTAT_P1_CH_BASE      = 5;
    localparam int BSTAT_RD_INFLIGHT_ACC = 20;
    localparam int BSTAT_WR_INFLIGHT_ACC = 21;
    localparam int BSTAT_RD_INFLIGHT_MAX = 22;
    localparam int BSTAT_WR_INFLIGHT_MAX = 23;
    localparam int BSTAT_ST_IDLE_CYCLES  = 24;
    localparam int BSTAT_ST_EXEC_CYCLES  = 25;
    localparam int BSTAT_ST_WAIT_CYCLES  = 26;
    localparam int BSTAT_ST_PUSH_CYCLES  = 27;
    localparam int BSTAT_IDLE_CMD_EMPTY  = 28;
    localparam int BSTAT_P0_CH_BASE      = 29;
    // 44: sticky "an in-flight counter underflowed". Nonzero means every
    // occupancy/Little's-law figure from this batch is void — the host folds
    // it into identity_fail so a wrapped counter can never be published.
    localparam int BSTAT_INFLIGHT_UNDERFLOW = 44;

    // ---- window limiter cycle attribution (device_admission ds §5.1) -------
    // SEL is 6 bits, so 45..63 were free. These nine make the per-port address
    // channel's cycles add up:
    //
    //     C == req_fire + req_stall + window_blocked
    //          + limiter_other_idle + producer_idle
    //
    // and that identity is the whole point. Without it a low IP stall is
    // ambiguous: the engine may be waiting on the IP, or on a credit the
    // limiter would not give, or on nothing at all -- and those three call for
    // opposite conclusions about where the bottleneck is.
    localparam int BSTAT_P1_WINDOW_BLOCKED = 45;
    localparam int BSTAT_P0_WINDOW_BLOCKED = 46;
    localparam int BSTAT_P1_LIM_OTHER_IDLE = 47;
    localparam int BSTAT_P0_LIM_OTHER_IDLE = 48;
    localparam int BSTAT_P1_PRODUCER_IDLE  = 49;
    localparam int BSTAT_P0_PRODUCER_IDLE  = 50;
    // The interval watermark of O, cleared by CLEAR_ARM. Distinct from
    // RD/WR_INFLIGHT_MAX, which are watermarks since arming and therefore
    // include the warm-up: quoting one for the other reports a peak that
    // happened before the measurement started.
    localparam int BSTAT_WINDOW_O_MAX_IVL  = 51;
    localparam int BSTAT_WINDOW_R_MAX      = 52;
    localparam int BSTAT_WINDOW_UNDERFLOW  = 53;

    localparam int TGEN_TRACE_TS_W   = 48;
    localparam int TGEN_TRACE_RING   = 1024;

    typedef enum logic { TGEN_EV_ISSUE = 1'b0, TGEN_EV_DONE = 1'b1 } tgen_ev_kind_e;

    typedef struct packed {
        logic [TGEN_TRACE_TS_W-1:0] timestamp;  // 48  shared ts_now
        logic                       kind;       //  1  tgen_ev_kind_e
        logic                       dir;        //  1  0=read 1=write
        logic [3:0]                 cache_hint; //  4  a{r,w}user[3:0]
        logic                       target_hdm; //  1  a{r,w}user[5]
        logic                       d2h_bypass; //  1  a{r,w}user[4]
        logic [11:0]                op_id;      // 12  current_id
        logic [45:0]                addr;       // 46  a{r,w}addr[51:6]
        logic [1:0]                 resp;       //  2  rresp/bresp on DONE
    } tgen_evt_t;

    // 68-bit non-ts value V. MUST match tgen_trace_decode() bit positions:
    //   [67] kind [66] dir [65:62] cache_hint [61] target_hdm [60] d2h_bypass
    //   [59:48] op_id [47:2] addr [1:0] resp
    function automatic logic [67:0] tgen_evt_v(tgen_evt_t e);
        return {e.kind, e.dir, e.cache_hint, e.target_hdm, e.d2h_bypass,
                e.op_id, e.addr, e.resp};
    endfunction
    function automatic logic [63:0] tgen_trace_data_lo(tgen_evt_t e);
        logic [67:0] v; v = tgen_evt_v(e); return v[63:0];
    endfunction
    // DATA_HI = {ts[47:0], 12'h0, V[67:64]} -> host reads ts at [63:16], V[67:64] at [3:0].
    function automatic logic [63:0] tgen_trace_data_hi(tgen_evt_t e);
        logic [67:0] v; v = tgen_evt_v(e); return {e.timestamp, 12'h0, v[67:64]};
    endfunction

endpackage : traffic_generator_pkg
