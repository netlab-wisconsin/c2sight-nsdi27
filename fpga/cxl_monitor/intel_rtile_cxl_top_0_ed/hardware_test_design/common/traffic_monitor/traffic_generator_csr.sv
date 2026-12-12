/*
* Traffic Generator — CSR Domain
* Author: Peichen Guo
* Email: pguo36@wisc.edu
*
* Lives entirely in ip2csr_avmm_clk (the AVMM/CSR clock). Owns the
* host-visible configuration and status registers, snapshots a tgen_cmd_t on
* DATA_FRAME_VALID / SOFT_RESET and pushes it through the CSR→AXI command
* FIFO, then drains the AXI→CSR response FIFO into host-visible shadow
* registers. See TODO.md for the CDC architecture.
*
* The host's register layout and access semantics are unchanged from the
* monolithic traffic_generator: write cfg regs → poll DEVICE_READY → write
* DATA_FRAME_VALID → poll LAST_TASK_DONE → read debug regs → ack with
* TASK_DONE_ACK.
*/
`timescale 1ns/1ps
import traffic_generator_pkg::*;

module traffic_generator_csr (
    input  logic        clk,
    input  logic        reset_n,

    // ========================================================================
    // AVMM Slave Interface (from Host)
    // ========================================================================
    input  logic [31:0] address,
    input  logic        read,
    input  logic        write,
    input  logic [63:0] writedata,
    input  logic [7:0]  byteenable,
    output logic [63:0] readdata,
    output logic        readdatavalid,
    output logic        waitrequest,
    input  logic        poison,

    // ========================================================================
    // CSR → AXI Command FIFO (write side, in clk)
    // ========================================================================
    output tgen_cmd_t   cmd_data,
    input  logic        cmd_wrfull,
    output logic        cmd_wrreq,

    // ========================================================================
    // AXI → CSR Response FIFO (read side, in clk)
    // ========================================================================
    input  tgen_rsp_t   rsp_data,
    input  logic        rsp_rdempty,
    output logic        rsp_rdreq,

    // ========================================================================
    // Live status from AXI domain (already 2FF-synchronized in wrapper)
    // ========================================================================
    input  logic        axi_engine_idle_sync,
    // AXI valid/ready bits — each individually 2FF-synchronized for debug
    // visibility. Bits may be momentarily skewed relative to each other; do
    // not use this snapshot for protocol decisions (it's read-only debug).
    input  logic        axi1_awvalid_sync, axi1_awready_sync,
    input  logic        axi1_wvalid_sync,  axi1_wready_sync,
    input  logic        axi1_bvalid_sync,  axi1_bready_sync,
    input  logic        axi1_arvalid_sync, axi1_arready_sync,
    input  logic        axi1_rvalid_sync,  axi1_rready_sync,

    // ========================================================================
    // Unified-trace readout frame. Pop side of the AXI->CSR trace ring (the
    // wrapper's async fifo) + a toggle that re-zeroes the readout in step with
    // the ring on a global timeline reset.
    // ========================================================================
    input  tgen_evt_t   trace_pop_data,
    input  logic        trace_pop_vld,
    output logic        trace_pop_rdy,
    input  logic        trace_rst_toggle,

    // ========================================================================
    // Batch-stats counter file (spec §3 protocol). CLEAR_ARM and SHUTTER cross
    // to the AXI domain as toggles; the gray-coded snapshot seq comes back
    // 2FF-synced. sel/val cross unsynchronized — quasi-static by protocol, and
    // bounded by a set_max_delay in constraints/cxltyp2_ed.sdc.
    // ========================================================================
    output logic [5:0]  bstat_sel,
    output logic        bstat_clear_toggle,
    output logic        bstat_shutter_toggle,
    input  logic [7:0]  bstat_seq_gray_sync,
    input  logic [63:0] bstat_val,

    // ========================================================================
    // Walker banks (0x400-0x5FF, one per port). See the walker block in
    // traffic_generator_pkg.sv and spec §4.
    //   walk_bank        BASE + 16 BASIS, quasi-static CSR -> AXI. The engine
    //                    samples it on cfg_load ONLY, several cycles after the
    //                    last bank write (the command goes through the dcfifo),
    //                    and the host only writes it while the port is idle.
    //                    Bounded by a set_max_delay, not a false path.
    //   walk_step_toggle level toggle per STEP write; the AXI side syncs it and
    //                    edge-detects one shadow step. Same mechanism as
    //                    bstat_clear_toggle.
    //   walk_rb          engine state coming back, quasi-static the other way:
    //                    the host contract (spec §4.3 rule 4) is to read it
    //                    only while the port is quiescent.
    // ========================================================================
    // PACKED arrays, not unpacked: an unpacked-array port is legal SV but its
    // propagation through a hierarchy is not uniformly implemented (measured
    // 2026-08-22: Verilator 5.012 delivered a constant 0 to the container for
    // an unpacked `tgen_walk_bank_t [2]` port while the driver held the real
    // value, silently). Everything here is packed, so the port is one wide
    // vector and index [p] is a plain bit-range.
    output tgen_walk_bank_t [1:0] walk_bank,
    output logic            [1:0] walk_step_toggle,
    input  tgen_walk_rb_t   [1:0] walk_rb,
    //   pw_bank          the per-port AXI byte strobe, quasi-static CSR -> AXI
    //                    on exactly the same terms as walk_bank: the engine
    //                    samples it on cfg_load, so it must be written BEFORE
    //                    the CONFIG/LAUNCH it is meant to affect.
    //   pw_rb            the W-handshake witness coming back. Free-running in
    //                    the AXI domain and read without a shutter, so it is
    //                    valid by protocol only while the port is quiescent.
    output tgen_pw_bank_t   [1:0] pw_bank,
    input  tgen_pw_rb_t     [1:0] pw_rb,

    // ========================================================================
    // Global AXI outstanding window (device_admission ds 2026-09-08 §2)
    // ========================================================================
    // Quasi-static out, free-running status in. Not a command-packet field:
    // there is ONE credit pool for both engines, so a per-port snapshot has no
    // meaning, and the limiter samples the bus itself on a launch pulse from a
    // drained pool.
    output logic [15:0] cfg_window_n_o,
    input  logic [63:0] window_status
);

    // ========================================================================
    // Host-visible configuration registers
    // ========================================================================
    logic [63:0] cfg_address;
    logic [63:0] cfg_pattern;
    logic [63:0] cfg_pattern_delta;
    logic [31:0] cfg_times;
    logic [31:0] cfg_stride;
    logic [11:0] cfg_cache_hint;
    logic [TGEN_MODE_WIDTH-1:0] cfg_mode;  // serialize / fence_writes / pressure
    logic [31:0] cfg_rate_inc;             // issue-rate cap; 0 = unpaced
    // Global AXI outstanding cap (device_admission ds 2026-09-08 §2). STICKY
    // config exactly like cfg_rate_inc, but it does NOT ride the command
    // packet: the limiter lives in the axi_clk domain beside both engines and
    // there is ONE pool, so a per-port snapshot would be meaningless. It
    // crosses as a held quasi-static bus and the limiter samples it on a
    // launch pulse from a drained pool.
    logic [15:0] cfg_window_n;
    logic [31:0] cfg_pressure_ops;         // pressure op limit; 0 = manual-stop

    // Host-visible control bits. soft_reset / data_frame_valid / cmd_pending
    // behave as "pending" flags: cleared once the cmd is pushed into the FIFO.
    // task_done_ack is one-shot: clears the rsp shadow then self-clears.
    logic        data_frame_valid;
    logic        soft_reset;
    logic        task_done_ack;
    // TGEN_CMD port (replicated-single-port plan §3). A write arms cmd_pending
    // with the requested kind; the push below sends it with the CURRENT config
    // registers as payload, which is what lets one config bank serve both
    // ports (write regs, CONFIG_P1, rewrite regs, CONFIG_P0, START_BOTH).
    logic        cmd_pending;
    logic [2:0]  cmd_kind_r;

    // ========================================================================
    // Shadow registers populated from the rsp FIFO
    // ========================================================================
    // PORT 1 keeps the historical shadow registers and the historical addresses
    // (TGEN_LAST_TASK_DONE / TGEN_DBG_*), so every existing host tool sees
    // exactly what it saw before two engines existed. `last_task_done` carries
    // the AGGREGATE status, which for a legacy single-port launch is port 1's
    // own status — identical by construction.
    logic        rsp_valid;          // 1 = a completion is sitting in shadow
    logic [2:0]  last_task_done;     // aggregate: see tgen_agg_status()
    logic        cycles_ovfl;
    logic [31:0] last_task_cycles;
    logic [1:0]  error_resp;
    logic        is_write_task;
    logic [2:0]  task_state_shadow;
    logic [11:0] current_id_shadow;
    logic [31:0] req_counter_shadow;
    logic [31:0] resp_counter_shadow;
    logic [63:0] current_addr_shadow;
    // PORT 0 shadow, exposed at the new TGEN_P0_* addresses.
    logic [2:0]  p0_status;
    logic        p0_cycles_ovfl;
    logic [31:0] p0_cycles;
    logic [31:0] p0_req_counter;
    logic [31:0] p0_resp_counter;
    logic [63:0] p0_current_addr;

    // ---- batch-stats readout state (spec §3 protocol) ----------------------
    // Host contract, enforced by convention not by hardware: only ONE shutter
    // may be outstanding, and no shutter may be issued between the first and
    // last SEL/VAL read of a snapshot. Nothing here prevents a mid-readout
    // shutter from tearing the 45 values across two snapshots.
    logic [5:0] bstat_sel_r;
    logic       bstat_clear_toggle_r, bstat_shutter_toggle_r;
    logic       bstat_pending;
    logic [7:0] bstat_seq_at_shutter;

    function automatic logic [7:0] bstat_gray2bin(input logic [7:0] g);
        logic [7:0] b; b[7] = g[7];
        for (int i = 6; i >= 0; i--) b[i] = b[i+1] ^ g[i];
        return b;
    endfunction
    wire [7:0] bstat_seq = bstat_gray2bin(bstat_seq_gray_sync);

    assign bstat_sel            = bstat_sel_r;
    assign bstat_clear_toggle   = bstat_clear_toggle_r;
    assign bstat_shutter_toggle = bstat_shutter_toggle_r;

    // ========================================================================
    // AVMM mask
    // ========================================================================
    logic [63:0] mask;
    always_comb begin
        mask = 64'h0;
        for (int i = 0; i < 8; i++) begin
            if (byteenable[i]) mask[i*8 +: 8] = 8'hFF;
        end
    end

    // ========================================================================
    // Walker bank state + decode (spec §4.1/§4.2)
    // ========================================================================
    // These are STICKY CONFIG, exactly like cfg_mode / cfg_rate_inc: they
    // survive SOFT_RESET, task completion and process exit. That is a host
    // contract, not an oversight — the driver writes CTRL on EVERY launch path
    // (0 when the task does not walk), so one process's walk_en cannot turn the
    // next process's stride task into a walk (spec D8).
    tgen_walk_bank_t [1:0] wk_bank;
    // STICKY, like every other config register, and reset to FULL LINE. The
    // host mirrors that polarity (tgen_config_t.wstrb == 0 means full line), so
    // a caller that has never heard of partial writes cannot inherit a mask
    // another process left behind — the driver rewrites this on every launch.
    logic [1:0][63:0]      pw_wstrb;
    tgen_walk_cfg_t  [1:0] wk_ctrl;
    logic            [1:0] wk_step_toggle_r;

    wire        in_walk = (address[21:9] == 13'h2);          // 0x400 .. 0x5FF
    wire        wk_p    = address[8];                        // bank == port
    wire [7:0]  wk_off  = address[7:0];
    wire        wk_is_basis = (wk_off >= TGEN_WALK_OFF_BASIS0) &&
                              (wk_off <  TGEN_WALK_OFF_CTRL) &&
                              (wk_off[2:0] == 3'd0);
    wire [4:0]  wk_jx   = wk_off[7:3] - 5'd1;                // 0x08 -> 0 ... 0x80 -> 15
    wire [3:0]  wk_j    = wk_jx[3:0];

    // BASIS registers hold PA[51:6] only (spec D9): [5:0] is the line offset,
    // which is not walkable, and [63:52] is above the trace's address field.
    // Both read as 0 and ignore writes, so a host that forgets to shift sees it
    // immediately in the readback compare instead of issuing to a wrong line.
    wire [63:0] wk_basis_rd = {12'h0, wk_bank[wk_p].basis[wk_j], 6'h0};
    wire [63:0] wk_basis_wr = (writedata & mask) | (wk_basis_rd & ~mask);
    wire [63:0] wk_ctrl_rd  = tgen_walk_ctrl_pack(wk_ctrl[wk_p]);
    wire [63:0] wk_ctrl_wr  = (writedata & mask) | (wk_ctrl_rd & ~mask);

    assign walk_bank        = wk_bank;
    assign pw_bank[1].wstrb = pw_wstrb[1];
    assign pw_bank[0].wstrb = pw_wstrb[0];
    assign cfg_window_n_o   = cfg_window_n;
    assign walk_step_toggle = wk_step_toggle_r;

    // ========================================================================
    // AVMM Handshake FSM (read latency = 0; matches clst_monitor convention)
    // ========================================================================
    enum int unsigned { AVMM_IDLE = 0, AVMM_WRITE = 2, AVMM_READ = 4 }
        avmm_state, avmm_next_state;

    always_comb begin : avmm_next_state_logic
        avmm_next_state = AVMM_IDLE;
        case (avmm_state)
            AVMM_IDLE: begin
                if (write)      avmm_next_state = AVMM_WRITE;
                else if (read)  avmm_next_state = AVMM_READ;
                else            avmm_next_state = AVMM_IDLE;
            end
            AVMM_WRITE: avmm_next_state = AVMM_IDLE;
            AVMM_READ:  avmm_next_state = AVMM_IDLE;
            default:    avmm_next_state = AVMM_IDLE;
        endcase
    end

    always_ff @(posedge clk) begin
        if (!reset_n) avmm_state <= AVMM_IDLE;
        else          avmm_state <= avmm_next_state;
    end

    always_comb begin
        case (avmm_state)
            AVMM_IDLE:  begin waitrequest = 1'b1; readdatavalid = 1'b0; end
            AVMM_WRITE: begin waitrequest = 1'b0; readdatavalid = 1'b0; end
            AVMM_READ:  begin waitrequest = 1'b0; readdatavalid = 1'b1; end
            default:    begin waitrequest = 1'b1; readdatavalid = 1'b0; end
        endcase
    end

    // ========================================================================
    // DEVICE_READY (host-visible)
    // ========================================================================
    // True when: AXI engine is idle (synchronized), no completion sitting in
    // shadow waiting for ACK, no cmd queued in this CSR side, and the cmd
    // FIFO has space. Mirrors TODO.md §6.
    wire device_ready = axi_engine_idle_sync
                      && !rsp_valid
                      && !data_frame_valid
                      && !soft_reset
                      && !cmd_pending
                      && !cmd_wrfull;

    // ========================================================================
    // Host write path
    // ========================================================================
    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            cfg_address       <= 64'h0;
            cfg_pattern       <= 64'h0;
            cfg_pattern_delta <= 64'h0;
            cfg_times         <= 32'd1;
            cfg_stride        <= 32'd64;
            cfg_cache_hint    <= 12'h0;
            cfg_mode          <= '0;
            cfg_rate_inc      <= 32'h0;
            cfg_window_n      <= 16'h0;
            cfg_pressure_ops  <= 32'd0;
            data_frame_valid  <= 1'b0;
            soft_reset        <= 1'b0;
            task_done_ack     <= 1'b0;
            cmd_pending       <= 1'b0;
            cmd_kind_r        <= TGEN_CMD_LAUNCH_LEGACY;
            bstat_sel_r          <= 6'h0;
            bstat_clear_toggle_r <= 1'b0;
            bstat_shutter_toggle_r <= 1'b0;
            bstat_pending        <= 1'b0;
            bstat_seq_at_shutter <= 8'h0;
            wk_bank          <= '0;
            wk_ctrl          <= '0;
            wk_step_toggle_r <= '0;
            // FULL LINE at reset: an image that has this register still starts
            // out behaving exactly like one that does not.
            pw_wstrb[1]      <= TGEN_WSTRB_FULL;
            pw_wstrb[0]      <= TGEN_WSTRB_FULL;
        end else begin
            // Auto-clear pending flags once the cmd push lands in the FIFO.
            // Priority below matches the push's own: reset, then TGEN_CMD, then
            // the legacy launch — so only the flag that was actually sent is
            // cleared and the others still get their turn.
            if (cmd_wrreq) begin
                if (soft_reset)            soft_reset       <= 1'b0;
                else if (cmd_pending)      cmd_pending      <= 1'b0;
                else if (data_frame_valid) data_frame_valid <= 1'b0;
            end

            // task_done_ack is a one-shot: it clears the rsp shadow on the
            // cycle it asserts, then self-clears so a long-held host write
            // doesn't repeatedly re-arm it.
            if (task_done_ack) task_done_ack <= 1'b0;

            // snapshot_pending clears once the AXI-domain seq has advanced past
            // the value it held when SHUTTER was issued.
            // PLACEMENT IS LOAD-BEARING: this must come BEFORE the write case,
            // so that a SHUTTER arriving in the same cycle wins (last NBA wins).
            // Placed after, a shutter issued while a previous one is still
            // pending would set pending and then immediately clear it, and the
            // host — seeing pending=0 with an advanced seq — would drain the
            // PREVIOUS snapshot. Spec §3 permits mid-run interval shutters, so
            // that path is reachable.
            if (bstat_pending && (bstat_seq != bstat_seq_at_shutter))
                bstat_pending <= 1'b0;

            if (avmm_state == AVMM_IDLE && write && !poison && in_walk) begin
                // Walker bank. Decoded on the FULL offset, ahead of the
                // 0x2xx case, because the two ranges are disjoint by
                // construction and address[21:0] never matches both.
                if (wk_off == TGEN_WALK_OFF_BASE)
                    wk_bank[wk_p].base <= (writedata & mask) |
                                          (wk_bank[wk_p].base & ~mask);
                else if (wk_is_basis)
                    wk_bank[wk_p].basis[wk_j] <=
                        wk_basis_wr[TGEN_WALK_KHI:TGEN_WALK_KLO];
                else if (wk_off == TGEN_WALK_OFF_CTRL)
                    wk_ctrl[wk_p] <= tgen_walk_ctrl_unpack(wk_ctrl_wr);
                else if (wk_off == TGEN_PW_OFF_WSTRB)
                    // Byte-enable merged like every other config register, so a
                    // 32-bit half-write cannot half-clear the strobe. WITNESS,
                    // ID and PBEATS are read-only and fall through.
                    pw_wstrb[wk_p] <= (writedata & mask) |
                                      (pw_wstrb[wk_p] & ~mask);
                else if (wk_off == TGEN_WALK_OFF_STEP && writedata[0])
                    // A pulse, not a level: one toggle per STEP write. The AXI
                    // side drops a step that arrives while the engine is not in
                    // EXEC_REQ or has no address in the slot — steps are not
                    // queued, which is why the host polls STATUS.cnt.
                    wk_step_toggle_r[wk_p] <= ~wk_step_toggle_r[wk_p];
            end else if (avmm_state == AVMM_IDLE && write && !poison) begin
                case (address[21:0])
                    TGEN_ADDRESS_REG:       cfg_address       <= (writedata & mask) | (cfg_address & ~mask);
                    TGEN_PATTERN_REG:       cfg_pattern       <= (writedata & mask) | (cfg_pattern & ~mask);
                    TGEN_PATTERN_DELTA_REG: cfg_pattern_delta <= (writedata & mask) | (cfg_pattern_delta & ~mask);
                    TGEN_TIMES_REG:         cfg_times         <= (writedata[31:0] & mask[31:0]) | (cfg_times & ~mask[31:0]);
                    TGEN_STRIDE_REG:        cfg_stride        <= (writedata[31:0] & mask[31:0]) | (cfg_stride & ~mask[31:0]);
                    TGEN_CACHE_HINT_REG:    cfg_cache_hint    <= (writedata[11:0] & mask[11:0]) | (cfg_cache_hint & ~mask[11:0]);
                    TGEN_MODE_REG:          cfg_mode          <= (writedata[TGEN_MODE_WIDTH-1:0] & mask[TGEN_MODE_WIDTH-1:0])
                                                                | (cfg_mode & ~mask[TGEN_MODE_WIDTH-1:0]);
                    TGEN_RATE_REG:          cfg_rate_inc      <= (writedata[31:0] & mask[31:0]) | (cfg_rate_inc & ~mask[31:0]);
                    TGEN_PRESSURE_OPS_REG:  cfg_pressure_ops  <= (writedata[31:0] & mask[31:0]) | (cfg_pressure_ops & ~mask[31:0]);
                    TGEN_WINDOW_CTRL_REG:   cfg_window_n      <= (writedata[15:0] & mask[15:0]) | (cfg_window_n & ~mask[15:0]);
                    TGEN_DATA_FRAME_VALID:  data_frame_valid  <= writedata[0];
                    TGEN_TASK_DONE_ACK:     task_done_ack     <= writedata[0];
                    TGEN_SOFT_RESET:        soft_reset        <= writedata[0];
                    TGEN_CMD_REG: begin
                        cmd_kind_r  <= writedata[2:0];
                        cmd_pending <= 1'b1;
                    end
                    TGEN_BSTAT_CTRL: begin
                        if (writedata[0]) bstat_clear_toggle_r <= ~bstat_clear_toggle_r;
                        if (writedata[1]) begin
                            bstat_shutter_toggle_r <= ~bstat_shutter_toggle_r;
                            bstat_pending          <= 1'b1;
                            bstat_seq_at_shutter   <= bstat_seq;
                        end
                    end
                    TGEN_BSTAT_SEL: bstat_sel_r <= (writedata[5:0] & mask[5:0])
                                                 | (bstat_sel_r & ~mask[5:0]);
                    default: ;
                endcase
            end
        end
    end

    // ========================================================================
    // CSR → AXI command push
    // ========================================================================
    // Build the packet combinationally from the live cfg regs. The push fires
    // for one cycle when a pending flag (data_frame_valid or soft_reset) is
    // set and the FIFO has space. Reset takes priority — that way a host
    // racing both writes is guaranteed the reset is processed first.
    // The payload is ALWAYS the live config registers; the kind decides what
    // the AXI controller does with them. Reset wins over an explicit command,
    // which wins over the legacy launch — so a host racing SOFT_RESET against
    // anything else is guaranteed the reset is processed first, exactly as
    // before two engines existed.
    wire [2:0] cmd_kind_now = soft_reset  ? 3'(TGEN_CMD_RESET_BOTH)
                            : cmd_pending ? cmd_kind_r
                            :               3'(TGEN_CMD_LAUNCH_LEGACY);

    always_comb begin
        cmd_data.kind = cmd_kind_now;
        // Walker CTRL is the ONE walker field that rides the packet, and it is
        // taken from the bank the command names: CONFIG_P0 carries bank 0,
        // everything else (CONFIG_P1, LAUNCH_LEGACY, and the payload-ignoring
        // START/STOP/RESET) carries bank 1. That is what makes
        //   write CTRL(1) -> CONFIG_P1 -> write CTRL(0) -> CONFIG_P0
        // give the two ports different walk configs out of one register bank,
        // the same trick the legacy config registers already use.
        cmd_data.cfg.walk          = (cmd_kind_now == 3'(TGEN_CMD_CONFIG_P0))
                                     ? wk_ctrl[0] : wk_ctrl[1];
        cmd_data.cfg.mode          = cfg_mode;
        cmd_data.cfg.pressure_ops  = cfg_pressure_ops;
        cmd_data.cfg.rate_inc      = cfg_rate_inc;
        cmd_data.cfg.cache_hint    = cfg_cache_hint;
        cmd_data.cfg.stride        = cfg_stride;
        cmd_data.cfg.times         = cfg_times;
        cmd_data.cfg.pattern_delta = cfg_pattern_delta;
        cmd_data.cfg.pattern       = cfg_pattern;
        cmd_data.cfg.address       = cfg_address;
    end

    assign cmd_wrreq = (soft_reset || cmd_pending || data_frame_valid) &&
                       !cmd_wrfull;

    // ========================================================================
    // AXI → CSR response drain → shadow regs
    // ========================================================================
    // Whenever the rsp FIFO has data and the previous shadow has been ack'd
    // (rsp_valid == 0), pop one packet and latch it. While rsp_valid == 1,
    // we hold the read — the host must call ACK before the next completion
    // can land. With a normal single-task model this is naturally true.
    assign rsp_rdreq = !rsp_rdempty && !rsp_valid;

    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            rsp_valid           <= 1'b0;
            last_task_done      <= TASK_INVALID;
            cycles_ovfl         <= 1'b0;
            last_task_cycles    <= 32'h0;
            error_resp          <= 2'b00;
            is_write_task       <= 1'b0;
            task_state_shadow   <= TASK_IDLE;
            current_id_shadow   <= 12'h0;
            req_counter_shadow  <= 32'h0;
            resp_counter_shadow <= 32'h0;
            current_addr_shadow <= 64'h0;
            p0_status           <= TASK_INVALID;
            p0_cycles_ovfl      <= 1'b0;
            p0_cycles           <= 32'h0;
            p0_req_counter      <= 32'h0;
            p0_resp_counter     <= 32'h0;
            p0_current_addr     <= 64'h0;
        end else begin
            // Latch the popped rsp. The FIFO presents q immediately when
            // !rdempty, so rsp_data is valid in the same cycle rdreq pulses.
            //
            // A reset-done rsp is NOT held in the shadow waiting for ACK —
            // the host's contract for soft reset is "write SOFT_RESET=1, then
            // wait until DEVICE_READY returns to 1." So we acknowledge the
            // reset internally: clear the shadow state, leave rsp_valid=0.
            if (rsp_rdreq) begin
                // Port 1 drives the historical shadow registers unconditionally
                // — every existing host tool reads its result from there and a
                // legacy launch only ever runs port 1.
                cycles_ovfl         <= rsp_data.p1.cycles_ovfl;
                last_task_cycles    <= rsp_data.p1.cycles;
                error_resp          <= rsp_data.p1.error_resp;
                is_write_task       <= rsp_data.p1.is_write_task;
                current_id_shadow   <= rsp_data.p1.current_id;
                req_counter_shadow  <= rsp_data.p1.req_counter;
                resp_counter_shadow <= rsp_data.p1.resp_counter;
                current_addr_shadow <= rsp_data.p1.current_addr;
                p0_status           <= rsp_data.p0.status;
                p0_cycles_ovfl      <= rsp_data.p0.cycles_ovfl;
                p0_cycles           <= rsp_data.p0.cycles;
                p0_req_counter      <= rsp_data.p0.req_counter;
                p0_resp_counter     <= rsp_data.p0.resp_counter;
                p0_current_addr     <= rsp_data.p0.current_addr;

                // A reset-done rsp is NOT held in the shadow waiting for ACK —
                // the host's contract for soft reset is "write SOFT_RESET=1,
                // then wait until DEVICE_READY returns to 1." So acknowledge
                // the reset internally: clear status, leave rsp_valid=0. The
                // forensic fields above keep whatever the rsp carried (the AXI
                // side preserves current_id across resets per CXL §2.2.2.5).
                if (rsp_data.is_reset_done) begin
                    rsp_valid           <= 1'b0;
                    last_task_done      <= TASK_INVALID;
                    cycles_ovfl         <= 1'b0;
                    last_task_cycles    <= 32'h0;
                    error_resp          <= 2'b00;
                    is_write_task       <= 1'b0;
                    task_state_shadow   <= TASK_IDLE;
                end else begin
                    rsp_valid           <= 1'b1;
                    last_task_done      <= rsp_data.status;
                    task_state_shadow   <= rsp_data.p1.task_state;
                end
            end

            // Host ACK clears the shadow. last_task_done returns to INVALID
            // so the next host poll correctly reports "no completion yet".
            if (task_done_ack && rsp_valid) begin
                rsp_valid        <= 1'b0;
                last_task_done   <= TASK_INVALID;
                last_task_cycles <= 32'h0;
                cycles_ovfl      <= 1'b0;
                error_resp       <= 2'b00;
            end

            // A soft-reset push implicitly ACKs any pending completion. The
            // host's expectation is "after writing SOFT_RESET, the shadow is
            // gone." Without this, an unack'd previous completion would block
            // the reset rsp from draining (rsp_rdreq is gated on !rsp_valid)
            // and DEVICE_READY would never return to 1.
            if (cmd_wrreq && soft_reset) begin
                rsp_valid        <= 1'b0;
                last_task_done   <= TASK_INVALID;
                last_task_cycles <= 32'h0;
                cycles_ovfl      <= 1'b0;
                error_resp       <= 2'b00;
            end
        end
    end

    // ========================================================================
    // Unified-trace readout (one self-report beat at a time, like a CLST/HDM
    // channel). Pops from the AXI->CSR trace ring; host reads STATUS/DATA_LO/
    // DATA_HI and pops via TGEN_TRACE_BEAT_DONE.
    // ========================================================================
    // global_reset_strobe reaches us as a toggle (generated in the axi_clk
    // domain by the wrapper); 2FF-sync + edge-detect to a CSR pulse so the
    // readout clears in step with the ring (wrapper aclr's it on the strobe).
    logic trace_rst_meta, trace_rst_sync, trace_rst_sync_d;
    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            trace_rst_meta   <= 1'b0;
            trace_rst_sync   <= 1'b0;
            trace_rst_sync_d <= 1'b0;
        end else begin
            trace_rst_meta   <= trace_rst_toggle;
            trace_rst_sync   <= trace_rst_meta;
            trace_rst_sync_d <= trace_rst_sync;
        end
    end
    wire trace_rst_pulse = trace_rst_sync ^ trace_rst_sync_d;

    logic        trace_beat_valid;
    logic [31:0] trace_seq;
    tgen_evt_t   trace_latched;

    wire trace_pop_ack = ~trace_beat_valid & trace_pop_vld;
    assign trace_pop_rdy = trace_pop_ack;
    wire trace_beat_done_we = (avmm_state == AVMM_IDLE) && write && !poison &&
                              (address[21:0] == TGEN_TRACE_BEAT_DONE) && writedata[0];

    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            trace_beat_valid <= 1'b0;
            trace_seq        <= '0;
            trace_latched    <= '0;
        end else if (trace_rst_pulse) begin
            trace_beat_valid <= 1'b0;
            trace_seq        <= '0;
            trace_latched    <= '0;
        end else begin
            if (trace_beat_done_we) begin
                trace_beat_valid <= 1'b0;
            end else if (trace_pop_ack) begin
                trace_beat_valid <= 1'b1;
                trace_latched    <= trace_pop_data;
                trace_seq        <= trace_seq + 1'b1;
            end
        end
    end

    // STATUS: [8] beat_valid, [63:32] seq (mirrors CLST/HDM).
    wire [63:0] trace_status_word = {trace_seq, 23'h0, trace_beat_valid, 8'h0};

    // ========================================================================
    // Host read path
    // ========================================================================
    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            readdata <= 64'h0;
        end else if (avmm_state == AVMM_IDLE && read && !poison && in_walk) begin
            case (wk_off)
                TGEN_WALK_OFF_BASE:    readdata <= wk_bank[wk_p].base & mask;
                TGEN_WALK_OFF_CTRL:    readdata <= wk_ctrl_rd & mask;
                // STATUS / ADDR_RB / ACC are the AXI side's registers crossing
                // back unsynchronized. Quasi-static by protocol: valid only
                // when the port is quiescent (spec §4.3 rule 4). Reading them
                // mid-ISSUE returns a torn value and the host must not.
                TGEN_WALK_OFF_STATUS:  readdata <= tgen_walk_status_pack(walk_rb[wk_p]) & mask;
                TGEN_WALK_OFF_ADDR_RB: readdata <= walk_rb[wk_p].addr_rb & mask;
                TGEN_WALK_OFF_ACC:     readdata <= walk_rb[wk_p].acc & mask;
                TGEN_WALK_OFF_ID:      readdata <= TGEN_WALK_ID_VALUE & mask;
                TGEN_PW_OFF_WSTRB:     readdata <= pw_wstrb[wk_p] & mask;
                // Same unsynchronized quasi-static crossing as WALK STATUS /
                // ADDR_RB / ACC: read them with the port quiescent or read a
                // torn value.
                TGEN_PW_OFF_WITNESS:   readdata <= pw_rb[wk_p].witness & mask;
                TGEN_PW_OFF_ID:        readdata <= TGEN_PW_ID_VALUE & mask;
                TGEN_PW_OFF_PBEATS:    readdata <=
                    {{(64-TGEN_PW_PBEATS_W){1'b0}}, pw_rb[wk_p].pbeats} & mask;
                // BASIS_j lands here; STEP is write-only and reads 0, and so
                // does what is left of the reserved tail. 0xB8-0xD0 are the
                // partial-write bank above; 0xD8-0xFF stay reserved, and their
                // zero is what a future capability probe will key on, exactly
                // as TGEN_PW_ID keys on this image's predecessors.
                default:               readdata <= wk_is_basis
                                                 ? (wk_basis_rd & mask) : 64'h0;
            endcase
        end else if (avmm_state == AVMM_IDLE && read && !poison) begin
            case (address[21:0])
                TGEN_TRACE_STATUS:  readdata <= trace_status_word & mask;
                TGEN_TRACE_DATA_LO: readdata <= tgen_trace_data_lo(trace_latched) & mask;
                TGEN_TRACE_DATA_HI: readdata <= tgen_trace_data_hi(trace_latched) & mask;
                TGEN_ADDRESS_REG:       readdata <= cfg_address & mask;
                TGEN_PATTERN_REG:       readdata <= cfg_pattern & mask;
                TGEN_PATTERN_DELTA_REG: readdata <= cfg_pattern_delta & mask;
                TGEN_TIMES_REG:         readdata <= {32'h0, cfg_times} & mask;
                TGEN_STRIDE_REG:        readdata <= {32'h0, cfg_stride} & mask;
                TGEN_CACHE_HINT_REG:    readdata <= {52'h0, cfg_cache_hint} & mask;
                TGEN_MODE_REG:          readdata <= {{(64-TGEN_MODE_WIDTH){1'b0}}, cfg_mode} & mask;
                TGEN_RATE_REG:          readdata <= {32'h0, cfg_rate_inc} & mask;
                TGEN_PRESSURE_OPS_REG:  readdata <= {32'h0, cfg_pressure_ops} & mask;
                TGEN_WINDOW_CTRL_REG:   readdata <= {48'h0, cfg_window_n} & mask;
                // The capability header. A bitstream WITHOUT the limiter has
                // no case for this offset and returns 0, which is exactly what
                // the host's tgen_window_probe() keys on -- so this constant
                // is the whole compatibility story and must not move.
                TGEN_WINDOW_CAP_REG:    readdata <= TGEN_WINDOW_CAP_VALUE & mask;
                // Free-running counters, no shutter: valid when the generator
                // is stopped, which is where the driver reads it. Published
                // occupancy comes from BSTAT's shuttered bank instead.
                TGEN_WINDOW_STATUS_REG: readdata <= window_status & mask;
                // [2:0] last kind written, [8] still queued toward the AXI side
                TGEN_CMD_REG:           readdata <= {55'h0, cmd_pending,
                                                     5'h0, cmd_kind_r} & mask;
                // Port-0 completion, same field layout as the port-1 registers
                TGEN_P0_STATUS:         readdata <= {p0_cycles,
                                                     28'h0, p0_cycles_ovfl,
                                                     p0_status} & mask;
                TGEN_P0_COUNTERS:       readdata <= {p0_resp_counter,
                                                     p0_req_counter} & mask;
                TGEN_P0_CURR_ADDR:      readdata <= p0_current_addr & mask;
                TGEN_DATA_FRAME_VALID:  readdata <= {63'h0, data_frame_valid} & mask;
                TGEN_DEVICE_READY:      readdata <= {63'h0, device_ready} & mask;
                // TGEN_LAST_TASK_DONE = {last_task_cycles[31:0], 28'h0,
                //                        cycles_ovfl, last_task_done[2:0]}
                TGEN_LAST_TASK_DONE:    readdata <= {last_task_cycles,
                                                     28'h0, cycles_ovfl,
                                                     last_task_done} & mask;
                TGEN_TASK_DONE_ACK:     readdata <= {63'h0, task_done_ack} & mask;
                // Snapshot-from-completion view (was live in the monolithic
                // module). After a task completes and before host ACK, these
                // hold the values the AXI side reported in the rsp packet.
                TGEN_DBG_STATE:         readdata <= {20'h0, current_id_shadow,
                                                      26'h0, error_resp,
                                                      is_write_task,
                                                      task_state_shadow} & mask;
                TGEN_DBG_COUNTERS:      readdata <= {resp_counter_shadow,
                                                     req_counter_shadow} & mask;
                TGEN_DBG_CURR_ADDR:     readdata <= current_addr_shadow & mask;
                // Live AXI channel snapshot — each bit individually 2FF
                // synchronized in the wrapper. May be skewed relative to each
                // other; debug-only.
                TGEN_DBG_AXI_CHAN:      readdata <= {{28'h0, axi1_rvalid_sync,  axi1_rready_sync,
                                                              axi1_arvalid_sync, axi1_arready_sync},
                                                     {26'h0, axi1_bvalid_sync,  axi1_bready_sync,
                                                             axi1_wvalid_sync,  axi1_wready_sync,
                                                             axi1_awvalid_sync, axi1_awready_sync}} & mask;
                TGEN_SOFT_RESET:        readdata <= {63'h0, soft_reset} & mask;
                // Batch-stats readout: CTRL = {pending, seq}, VAL = shadow[SEL].
                TGEN_BSTAT_CTRL:        readdata <= {55'h0, bstat_pending, bstat_seq} & mask;
                TGEN_BSTAT_SEL:         readdata <= {58'h0, bstat_sel_r} & mask;
                TGEN_BSTAT_VAL:         readdata <= bstat_val & mask;
                default:                readdata <= 64'h0;
            endcase
        end
    end

`ifndef SYNTHESIS
    always @(posedge clk) begin
        if (cmd_wrreq) begin
            $display("[%0t] [TGEN_CSR] cmd pushed: kind=%0d addr=0x%016h times=%0d hint=0x%03h",
                     $time, cmd_data.kind,
                     cfg_address, cfg_times, cfg_cache_hint);
        end
        if (rsp_rdreq) begin
            $display("[%0t] [TGEN_CSR] rsp popped: agg=0x%01h reset_done=%0d p1(st=0x%01h cyc=%0d) p0(st=0x%01h cyc=%0d)",
                     $time, rsp_data.status, rsp_data.is_reset_done,
                     rsp_data.p1.status, rsp_data.p1.cycles,
                     rsp_data.p0.status, rsp_data.p0.cycles);
        end
    end
`endif

endmodule : traffic_generator_csr
