/*
* Traffic Generator — global AXI outstanding-window limiter.
* Author: Peichen Guo
* Email: pguo36@wisc.edu
*
* Spec: doc/specs/2026-09-08-device-outstanding-window-ds.zh.md §2 (the window
* contract), §5.1 (the cycle-attribution counters).
* Execution sheet: doc/specs/2026-09-08-device-admission-plan.zh.md Task 2.
*
* WHAT IT CAPS. The number of AXI requests that have been ACCEPTED on an
* address channel and have not yet completed on their response channel:
*
*     read   +1 on ARVALID && ARREADY,   -1 on RVALID && RREADY && RLAST
*     write  +1 on AWVALID && AWREADY,   -1 on BVALID && BREADY
*
* Accept 8, complete 2, and O is 6. A VALID that is being backpressured has
* not been accepted and is not counted. This is NOT the IP's MSHR count and
* NOT the number of transactions in flight on the CXL link: one AXI request
* can turn into a demand plus an eviction downstream.
*
* ONE POOL FOR BOTH ENGINES. `cfg_max_outstanding` is GLOBAL. With N = 1 and
* two active ports there is exactly one request in flight and the arbiter
* alternates; a per-port cap of 1 would be two. Plotting a per-port run on a
* global axis is the single easiest way to misread this experiment, so the
* pool is shared here and the host has no per-port knob at all.
*
* WHY RESERVATIONS EXIST — the AXI rule that makes the obvious design illegal.
* AXI4 forbids withdrawing VALID once asserted (§A3.2.1). If both engines
* simply gated their VALID on a shared `O < N`, then port 1 asserting VALID
* and port 0 accepting a request in the same cycle would force port 1 to
* deassert an already-asserted VALID. So a credit is RESERVED before the
* engine is allowed to present its offer:
*
*     grant           R++            the engine may now assert VALID
*     address fire    R--, O++       the reservation became outstanding
*     completion      O--            the outstanding slot is free again
*
* and the invariant the scoreboard checks every cycle is O + R <= N.
*
* NEXT-CYCLE CREDIT RETURN. A completion frees its slot for a grant on the
* FOLLOWING cycle; there is no combinational path from a response channel to
* an address VALID. That costs one PLD cycle (2.5 ns) of issue latency per
* request at small N and is recorded as `credit_return_policy = next_cycle`
* in the run manifest, because at N = 1 it is a visible part of the measured
* rate and must not be read as device latency.
*
* BARRIERS ARE OUTSIDE THE WINDOW. A fence barrier AW (awuser[3:0] = 0011) is
* an extended op, not a user request: the engine asserts AWVALID for it
* without consulting the issue gate, and the ds counts only non-barrier AW.
* Counting it in O without granting it a credit would break the invariant, so
* it is excluded from both. The window experiment disables fencing; a fenced
* run with a finite N is refused at the host.
*
* BYPASS IS BIT-FOR-BIT THE OLD ENGINE. cfg_max_outstanding == 0 raises
* `win_bypass`, and the engine then ignores the credit entirely rather than
* waiting a cycle for a grant that is always given. Without that, every
* pre-limiter caller would silently acquire one cycle of issue latency.
*/
`timescale 1ns/1ps
import traffic_generator_pkg::*;

module traffic_generator_window #(
    parameter int NPORT = 2
) (
    input  logic axi_clk,
    input  logic axi_reset_n,

    // ---- configuration (quasi-static; latched on cfg_latch) --------------
    // The host may only change N while the generator is drained, which the L1
    // driver enforces by reading TGEN_WINDOW_STATUS first. Latching here on
    // the launch pulse is the second line of defence: a mid-flight CSR write
    // cannot reach the live comparison.
    input  logic [15:0] cfg_max_outstanding,
    input  logic        cfg_latch,

    // ---- credit interface to the engines ----------------------------------
    input  logic [NPORT-1:0] win_req,     // engine has an offer ready and no credit
    output logic [NPORT-1:0] win_grant,   // one-cycle grant pulse
    output logic             win_bypass,  // N == 0: ignore the credit entirely

    // ---- handshake observation (address side, barrier already excluded) ---
    input  logic [NPORT-1:0] ar_fire,
    input  logic [NPORT-1:0] aw_fire,
    input  logic [NPORT-1:0] r_last_fire,
    input  logic [NPORT-1:0] b_fire,

    // ---- the engine's own view, for the cycle attribution -----------------
    input  logic [NPORT-1:0] addr_valid,  // ARVALID or non-barrier AWVALID

    // ---- readback ---------------------------------------------------------
    output logic [15:0] outstanding,
    output logic [15:0] reserved,
    output logic [15:0] interval_max,
    output logic        underflow,
    output logic        drained,

    // ---- cycle attribution for BSTAT (ds §5.1) ----------------------------
    output logic [NPORT-1:0] window_blocked,     // want to offer, pool is full
    output logic [NPORT-1:0] limiter_other_idle, // want to offer, pool has room,
                                                 // arbitration has not granted yet
    output logic [NPORT-1:0] producer_idle,      // nothing offered at all
    input  logic             interval_clear      // reset the interval watermark
);

    logic [15:0] n_cfg;
    logic [15:0] o_cnt, r_cnt;
    logic [NPORT-1:0] held;      // this port is holding a granted credit
    logic [NPORT-1:0] rr_ptr;    // round-robin: 1 bit is enough for 2 ports
    logic rr;

    assign win_bypass  = (n_cfg == 16'd0);
    assign outstanding = o_cnt;
    assign reserved    = r_cnt;
    assign drained     = (o_cnt == 16'd0) && (r_cnt == 16'd0);

    // ---- how many credits are free THIS cycle ------------------------------
    // Deliberately computed from the REGISTERED o_cnt and r_cnt, not from this
    // cycle's completions: that is the next-cycle credit return policy, and it
    // is what keeps the response channels off the address channel's timing
    // path. `free` saturates at NPORT because at most one grant per port per
    // cycle is useful.
    logic [16:0] used;
    logic [16:0] free_raw;
    logic [1:0]  free_n;
    always_comb begin
        used     = {1'b0, o_cnt} + {1'b0, r_cnt};
        free_raw = ({1'b0, n_cfg} >= used) ? ({1'b0, n_cfg} - used) : 17'd0;
        free_n   = (free_raw >= 17'd2) ? 2'd2
                 : (free_raw == 17'd1) ? 2'd1 : 2'd0;
    end

    // ---- grant arbitration -------------------------------------------------
    // Round robin, and it is load-bearing at N = 1: with a single credit and
    // both engines asking every cycle, a fixed priority would starve one port
    // completely and the run would be a single-port measurement under a
    // two-port name.
    // NO VARIABLE IS DECLARED INSIDE THE always_comb, and that is not style.
    // The linter inferred a LATCH for a block-local `taken` and a block-local
    // loop index here: a declaration with an initialiser inside a combinational
    // block is not assigned on every control path, and Quartus would build
    // exactly that latch into the arbiter. Both live at module scope now and
    // are assigned unconditionally at the top of the block.
    logic [NPORT-1:0] want;
    logic [NPORT-1:0] grant_c;
    integer           arb_taken;
    integer           arb_port;
    always_comb begin
        want      = win_req & ~held;
        grant_c   = '0;
        arb_taken = 0;
        arb_port  = 0;
        if (win_bypass) begin
            // Every asking port is granted immediately. The engine ignores the
            // credit in bypass anyway; the grant is driven so the reservation
            // bookkeeping below stays consistent in both modes.
            grant_c = want;
        end else begin
            // Serve the round-robin winner first, then the other port.
            for (int k = 0; k < NPORT; k++) begin
                arb_port = (int'(rr) + k) % NPORT;
                if (want[arb_port] && arb_taken < int'(free_n)) begin
                    grant_c[arb_port] = 1'b1;
                    arb_taken = arb_taken + 1;
                end
            end
        end
    end
    assign win_grant = grant_c;

    // ---- cycle attribution (ds §5.1) --------------------------------------
    // Exhaustive and mutually exclusive, so that per port
    //     C == addr_fire + addr_stall + window_blocked
    //          + limiter_other_idle + producer_idle
    // holds over any window. A cycle where VALID is up belongs to the channel
    // bank (fire or IP stall) and never to the limiter: the request has been
    // offered, and the reason it is not moving is downstream, not here.
    always_comb begin
        for (int p = 0; p < NPORT; p++) begin
            window_blocked[p]     = 1'b0;
            limiter_other_idle[p] = 1'b0;
            producer_idle[p]      = 1'b0;
            if (!addr_valid[p]) begin
                if (want[p] && !win_bypass && free_n == 2'd0)
                    window_blocked[p] = 1'b1;
                else if (want[p] || held[p])
                    limiter_other_idle[p] = 1'b1;
                else
                    producer_idle[p] = 1'b1;
            end
        end
    end

    // ---- the counters ------------------------------------------------------
    // Signed intermediates wide enough for the worst case, checked for
    // underflow BEFORE they reach the unsigned counters: an error exit leaves
    // RREADY/BREADY tied high, so a response can arrive for a request a reset
    // already forgot. An unguarded subtract would wrap 16 bits to 0xFFFF and
    // every occupancy figure in the run would be garbage that still looks
    // plausible. The sticky flag is what makes that unpublishable.
    logic signed [18:0] o_next, r_next;
    logic [2:0] inc_o, dec_o, inc_r, dec_r;

    always_comb begin
        inc_o = 3'd0; dec_o = 3'd0; inc_r = 3'd0; dec_r = 3'd0;
        for (int p = 0; p < NPORT; p++) begin
            // A reservation is consumed only if one was actually HELD. In
            // bypass the engine never asks for a credit, so an unconditional
            // dec_r here would drive r_cnt negative on every accepted request
            // and raise the sticky underflow flag on a healthy legacy run.
            if (ar_fire[p] || aw_fire[p]) begin
                inc_o++;
                if (held[p]) dec_r++;
            end
            if (r_last_fire[p])           dec_o++;
            if (b_fire[p])                dec_o++;
            if (grant_c[p])               inc_r++;
        end
        o_next = $signed({3'b0, o_cnt}) + $signed({16'b0, inc_o})
                                        - $signed({16'b0, dec_o});
        r_next = $signed({3'b0, r_cnt}) + $signed({16'b0, inc_r})
                                        - $signed({16'b0, dec_r});
    end

    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            n_cfg <= 16'd0;
            o_cnt <= 16'd0; r_cnt <= 16'd0;
            held <= '0; rr <= 1'b0;
            interval_max <= 16'd0;
            underflow <= 1'b0;
        end else begin
            // N changes ONLY on a launch pulse, and only with the pool empty
            // of OUTSTANDING requests: a CSR write must not reach the live
            // comparison mid-stream, and a shrink must not leave more in
            // flight than the new cap allows.
            if (cfg_latch && o_cnt == 16'd0)
                n_cfg <= cfg_max_outstanding;

            if (o_next < 0) begin o_cnt <= 16'd0; underflow <= 1'b1; end
            else                  o_cnt <= o_next[15:0];
            if (!cfg_latch) begin
                if (r_next < 0) begin r_cnt <= 16'd0; underflow <= 1'b1; end
                else                  r_cnt <= r_next[15:0];
            end

            // RESERVATIONS DIE AT A LAUNCH, and they must die on both sides
            // together. The engine clears its own win_held on `start`; if the
            // limiter kept `held` and its reservation, R would stay one too
            // high for the rest of the run and at N = 1 the pool would never
            // hand out another credit. The controller only starts from idle,
            // so any credit outstanding at that moment is stale by
            // construction.
            if (cfg_latch) begin
                held  <= '0;
                r_cnt <= 16'd0;
            end else begin
                for (int p = 0; p < NPORT; p++) begin
                    if (grant_c[p])                       held[p] <= 1'b1;
                    else if (ar_fire[p] || aw_fire[p])    held[p] <= 1'b0;
                end
            end
            if (|grant_c) rr <= ~rr;

            // Interval watermark, cleared by the BSTAT arm. The batch-stats
            // RD_INFLIGHT_MAX is a watermark since CLEAR_ARM and therefore
            // includes the warm-up; this one is the observation interval's,
            // which is what a figure may quote.
            if (interval_clear)
                interval_max <= 16'd0;
            else if (o_next > 0 && o_next[15:0] > interval_max)
                interval_max <= o_next[15:0];
        end
    end

    // `rr_ptr` is kept as a named net so a wave dump shows the arbiter state
    // without expanding the always block.
    assign rr_ptr = {{(NPORT-1){1'b0}}, rr};

endmodule : traffic_generator_window
