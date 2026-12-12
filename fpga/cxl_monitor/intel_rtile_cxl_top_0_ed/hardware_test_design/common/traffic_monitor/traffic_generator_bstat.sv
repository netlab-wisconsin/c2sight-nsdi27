/*
* Traffic Generator — batch-stats counter file.
* Author: Peichen Guo
* Email: pguo36@wisc.edu
*
* Spec: doc/specs/2026-08-07-tgen-batch-stats-rtl-spec.md (§2 counters,
* §4 arming); per-port channel banks per the dual-port spec §10.
* Lives entirely in axi_clk (400 MHz). All counters 64-bit. Counting is
* armed by CLEAR_ARM and STARTS at the first task launch after arming, so
* bat_cycles never includes the host's MMIO ramp-up. SHUTTER atomically
* latches every live counter into the shadow bank in one cycle; the live
* counters keep running. Soft reset / global trace reset zero + disarm.
*/
`timescale 1ns/1ps
import traffic_generator_pkg::*;

module traffic_generator_bstat (
    input  logic axi_clk,
    input  logic axi_reset_n,

    input  logic clear_arm_strobe,
    input  logic shutter_strobe,
    input  logic disarm_strobe,

    input  logic in_idle, in_exec, in_wait, in_push,
    // PER PORT. Each engine owns its own fence sub-state, so the barrier
    // exclusion below has to follow the port that is fencing — a scalar would
    // let port 1's barrier suppress a real port-0 op from ops_issued.
    input  logic [1:0] in_fence,
    input  logic task_launch,
    input  logic task_done_push,
    input  logic cmd_rdempty,

    input  logic [1:0] ch_ar_valid, ch_ar_ready,
    input  logic [1:0] ch_aw_valid, ch_aw_ready,
    input  logic [1:0] ch_w_valid,  ch_w_ready,
    input  logic [1:0] ch_r_valid,  ch_r_ready, ch_r_last,
    input  logic [1:0] ch_b_valid,  ch_b_ready,

    // ---- window limiter cycle attribution (device_admission ds 2026-09-08) --
    // These three are what make a low IP stall readable. Without them a cell
    // with stall = 0 is ambiguous between "the IP took everything offered",
    // "the limiter would not let the engine offer" and "the engine had nothing
    // to offer", and those three support opposite conclusions. Together with
    // the existing AR/AW valid+stall bank they close the per-port identity
    //     C == fire + stall + blocked + other_idle + producer_idle.
    input  logic [1:0]  win_blocked,
    input  logic [1:0]  win_other_idle,
    input  logic [1:0]  win_prod_idle,
    input  logic [15:0] win_o_now,
    input  logic [15:0] win_r_now,
    input  logic        win_underflow,

    input  logic [5:0]  sel,
    output logic [63:0] sel_val,
    output logic [7:0]  seq_gray
);

    // NO module-level derived nets here. Verilator 5.020 freezes a net whose
    // only consumer is an always_ff indexing an unpacked array — every _stall
    // and _fire counter then reads exactly 0, silently. (Re-probed on 5.050
    // 2026-08-11: that bug no longer reproduces, but the inline style below is
    // synthesis-identical and costs nothing, so it stays as the defence.)
    // Every handshake term below is computed INLINE at its point of use, and
    // the two-term counts go through cnt2() applied to an expression, never to
    // a net.
    function automatic logic [1:0] cnt2(input logic [1:0] v);
        return {1'b0, v[1]} + {1'b0, v[0]};
    endfunction

    logic        armed, counting;
    logic [63:0] cnt    [0:TGEN_BSTAT_N-1];
    logic [63:0] shadow [0:TGEN_BSTAT_N-1];
    logic [7:0]  seq_bin;
    // live in-flight: measured implied concurrency ~104-184 per port, so 16 b
    // removes the width question entirely.
    logic [15:0] rd_inflight, wr_inflight;

    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            armed <= 1'b0; counting <= 1'b0;
            for (int i = 0; i < TGEN_BSTAT_N; i++) cnt[i] <= '0;
            rd_inflight <= '0; wr_inflight <= '0;
        end else if (clear_arm_strobe || disarm_strobe) begin
            // CLEAR_ARM zeroes + arms; a reset zeroes + disarms (a half-counted
            // batch must read as empty, not as a small number).
            armed    <= clear_arm_strobe && !disarm_strobe;
            counting <= 1'b0;
            for (int i = 0; i < TGEN_BSTAT_N; i++) cnt[i] <= '0;
            rd_inflight <= '0; wr_inflight <= '0;
        end else begin
            if (armed && !counting && task_launch) counting <= 1'b1;
            if (counting) begin
                // A. batch frame
                cnt[BSTAT_BAT_CYCLES] <= cnt[BSTAT_BAT_CYCLES] + 64'd1;
                if (!in_idle)
                    cnt[BSTAT_BAT_BUSY_CYCLES] <= cnt[BSTAT_BAT_BUSY_CYCLES] + 64'd1;
                if (task_done_push)
                    cnt[BSTAT_BAT_TASKS_DONE] <= cnt[BSTAT_BAT_TASKS_DONE] + 64'd1;
                // A user op is an AR fire, or an AW fire that is NOT a fence
                // barrier. The engine deliberately does not advance
                // req_counter during in_fence (traffic_generator_axi.sv
                // :331-351), so counting barrier AWs here would break the
                // spec's own `bat_ops_issued == Σ req_counter` identity under
                // --fence-writes. Same on the done side for the barrier's B.
                cnt[BSTAT_BAT_OPS_ISSUED] <= cnt[BSTAT_BAT_OPS_ISSUED]
                    + {62'h0, cnt2(ch_ar_valid & ch_ar_ready)}
                    + {62'h0, cnt2(ch_aw_valid & ch_aw_ready & ~in_fence)};
                cnt[BSTAT_BAT_OPS_DONE]   <= cnt[BSTAT_BAT_OPS_DONE]
                    + {62'h0, cnt2(ch_r_valid & ch_r_ready & ch_r_last)}
                    + {62'h0, cnt2(ch_b_valid & ch_b_ready & ~in_fence)};

                // B. per-channel handshake duty, both port banks.
                // Every condition is INLINE — see the note above the cnt2()
                // declaration. Do not hoist these into named nets.
                for (int p = 0; p < 2; p++) begin
                    automatic int base = (p == 1) ? BSTAT_P1_CH_BASE
                                                  : BSTAT_P0_CH_BASE;
                    if (ch_ar_valid[p])                      cnt[base+0]  <= cnt[base+0]  + 64'd1;
                    if (ch_ar_valid[p] && !ch_ar_ready[p])   cnt[base+1]  <= cnt[base+1]  + 64'd1;
                    if (ch_ar_valid[p] &&  ch_ar_ready[p])   cnt[base+2]  <= cnt[base+2]  + 64'd1;
                    if (ch_aw_valid[p])                      cnt[base+3]  <= cnt[base+3]  + 64'd1;
                    if (ch_aw_valid[p] && !ch_aw_ready[p])   cnt[base+4]  <= cnt[base+4]  + 64'd1;
                    if (ch_aw_valid[p] &&  ch_aw_ready[p])   cnt[base+5]  <= cnt[base+5]  + 64'd1;
                    if (ch_w_valid[p])                       cnt[base+6]  <= cnt[base+6]  + 64'd1;
                    if (ch_w_valid[p]  && !ch_w_ready[p])    cnt[base+7]  <= cnt[base+7]  + 64'd1;
                    if (ch_w_valid[p]  &&  ch_w_ready[p])    cnt[base+8]  <= cnt[base+8]  + 64'd1;
                    if (ch_r_valid[p])                       cnt[base+9]  <= cnt[base+9]  + 64'd1;
                    if (ch_r_valid[p]  && !ch_r_ready[p])    cnt[base+10] <= cnt[base+10] + 64'd1;
                    if (ch_r_valid[p]  &&  ch_r_ready[p])    cnt[base+11] <= cnt[base+11] + 64'd1;
                    if (ch_b_valid[p])                       cnt[base+12] <= cnt[base+12] + 64'd1;
                    if (ch_b_valid[p]  && !ch_b_ready[p])    cnt[base+13] <= cnt[base+13] + 64'd1;
                    if (ch_b_valid[p]  &&  ch_b_ready[p])    cnt[base+14] <= cnt[base+14] + 64'd1;
                end

                // C. outstanding-transaction occupancy (joint over both ports).
                // SATURATING, not wrapping: an error exit leaves rready/bready
                // tied 1, so late responses can arrive after a re-arm zeroed
                // the counter. An unguarded subtract wraps 16 bits to 0xFFFF
                // and pins rd_inflight_max/acc at garbage that the host would
                // publish as a Little's-law latency. The sticky underflow bit
                // is what makes that unpublishable.
                begin
                    automatic logic [1:0] rd_inc = cnt2(ch_ar_valid & ch_ar_ready);
                    automatic logic [1:0] rd_dec = cnt2(ch_r_valid & ch_r_ready & ch_r_last);
                    automatic logic [1:0] wr_inc = cnt2(ch_aw_valid & ch_aw_ready);
                    automatic logic [1:0] wr_dec = cnt2(ch_b_valid & ch_b_ready);
                    if (rd_inflight + {14'h0, rd_inc} >= {14'h0, rd_dec})
                        rd_inflight <= rd_inflight + {14'h0, rd_inc} - {14'h0, rd_dec};
                    else begin
                        rd_inflight <= '0;
                        cnt[BSTAT_INFLIGHT_UNDERFLOW] <= 64'd1;
                    end
                    if (wr_inflight + {14'h0, wr_inc} >= {14'h0, wr_dec})
                        wr_inflight <= wr_inflight + {14'h0, wr_inc} - {14'h0, wr_dec};
                    else begin
                        wr_inflight <= '0;
                        cnt[BSTAT_INFLIGHT_UNDERFLOW] <= 64'd1;
                    end
                end
                cnt[BSTAT_RD_INFLIGHT_ACC] <= cnt[BSTAT_RD_INFLIGHT_ACC]
                                            + {48'h0, rd_inflight};
                cnt[BSTAT_WR_INFLIGHT_ACC] <= cnt[BSTAT_WR_INFLIGHT_ACC]
                                            + {48'h0, wr_inflight};
                // 16-bit compares, not 64-bit: the watermark can never exceed
                // the 16-bit in-flight counter, and a 64-bit magnitude compare
                // in the 2.5 ns domain is the worst path in this module
                // (Quartus cannot infer the bound). Fmax insurance, same result.
                if (rd_inflight > cnt[BSTAT_RD_INFLIGHT_MAX][15:0])
                    cnt[BSTAT_RD_INFLIGHT_MAX] <= {48'h0, rd_inflight};
                if (wr_inflight > cnt[BSTAT_WR_INFLIGHT_MAX][15:0])
                    cnt[BSTAT_WR_INFLIGHT_MAX] <= {48'h0, wr_inflight};

                // D. FSM residency / idle attribution
                if (in_idle) cnt[BSTAT_ST_IDLE_CYCLES] <= cnt[BSTAT_ST_IDLE_CYCLES] + 64'd1;
                if (in_exec) cnt[BSTAT_ST_EXEC_CYCLES] <= cnt[BSTAT_ST_EXEC_CYCLES] + 64'd1;
                if (in_wait) cnt[BSTAT_ST_WAIT_CYCLES] <= cnt[BSTAT_ST_WAIT_CYCLES] + 64'd1;
                if (in_push) cnt[BSTAT_ST_PUSH_CYCLES] <= cnt[BSTAT_ST_PUSH_CYCLES] + 64'd1;
                if (in_idle && cmd_rdempty)
                    cnt[BSTAT_IDLE_CMD_EMPTY] <= cnt[BSTAT_IDLE_CMD_EMPTY] + 64'd1;

                // E. window limiter. Per port and inline, for the same
                // tool reason as the channel bank above (see the note over
                // cnt2): do not hoist these into named nets.
                if (win_blocked[1])    cnt[BSTAT_P1_WINDOW_BLOCKED] <= cnt[BSTAT_P1_WINDOW_BLOCKED] + 64'd1;
                if (win_blocked[0])    cnt[BSTAT_P0_WINDOW_BLOCKED] <= cnt[BSTAT_P0_WINDOW_BLOCKED] + 64'd1;
                if (win_other_idle[1]) cnt[BSTAT_P1_LIM_OTHER_IDLE] <= cnt[BSTAT_P1_LIM_OTHER_IDLE] + 64'd1;
                if (win_other_idle[0]) cnt[BSTAT_P0_LIM_OTHER_IDLE] <= cnt[BSTAT_P0_LIM_OTHER_IDLE] + 64'd1;
                if (win_prod_idle[1])  cnt[BSTAT_P1_PRODUCER_IDLE]  <= cnt[BSTAT_P1_PRODUCER_IDLE]  + 64'd1;
                if (win_prod_idle[0])  cnt[BSTAT_P0_PRODUCER_IDLE]  <= cnt[BSTAT_P0_PRODUCER_IDLE]  + 64'd1;
                // INTERVAL watermarks, cleared with the rest of the file by
                // CLEAR_ARM. The limiter keeps its own O watermark for the
                // status register; this one is the batch's, so a figure can
                // quote a peak that happened inside the measurement rather
                // than during the warm-up.
                if ({48'h0, win_o_now} > cnt[BSTAT_WINDOW_O_MAX_IVL])
                    cnt[BSTAT_WINDOW_O_MAX_IVL] <= {48'h0, win_o_now};
                if ({48'h0, win_r_now} > cnt[BSTAT_WINDOW_R_MAX])
                    cnt[BSTAT_WINDOW_R_MAX] <= {48'h0, win_r_now};
                if (win_underflow)
                    cnt[BSTAT_WINDOW_UNDERFLOW] <= 64'd1;
            end
        end
    end

    // Shutter shadow bank. shadow[i] <= cnt[i] captures the pre-increment
    // value of every counter on the same edge — a consistent snapshot.
    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            for (int i = 0; i < TGEN_BSTAT_N; i++) shadow[i] <= '0;
            seq_bin  <= '0;
            seq_gray <= '0;
        end else if (shutter_strobe) begin
            for (int i = 0; i < TGEN_BSTAT_N; i++) shadow[i] <= cnt[i];
            seq_bin  <= seq_bin + 8'd1;
            seq_gray <= (seq_bin + 8'd1) ^ ((seq_bin + 8'd1) >> 1);
        end
    end

    assign sel_val = (sel < TGEN_BSTAT_N[5:0]) ? shadow[sel] : 64'h0;

endmodule : traffic_generator_bstat
