/*
* Traffic Generator — AXI Domain container.
* Author: Peichen Guo
* Email: pguo36@wisc.edu
*
* Plan: docs/superpowers/plans/2026-08-12-tgen-replicated-single-port-bandwidth-plan.md
*
* Lives entirely in ip2hdm_clk (the CXL IP PLD/SIP clock). Holds TWO independent
* traffic_generator_engine instances — one per coherent AXI-MM port — plus the
* global controller that arms, starts, stops, resets and collects them, and the
* batch-stats counter file.
*
* The engines share NOTHING. No index allocator, no cursor, no task count, no
* token bucket. That is the whole point of the design (plan §1): the superseded
* shared-index allocator built the design's worst setup paths at 400 MHz
* (fit of 2026-08-11: -0.650 ns on allocated -> cfg_times-allocated -> grant_p0
* -> two cascaded 64-bit adds -> next_pattern), and replicating the proven
* single-port issuer removes them instead of trying to retime them.
*
* CDC rule (plan §2): the CSR domain never drives a per-port enable, start, stop
* or rate. It enqueues a command packet; this controller pops it and produces
* one-cycle pulses locally, so a two-port start is atomic in axi_clk by
* construction rather than by matching two CSR paths' latencies.
*/
`timescale 1ns/1ps
import traffic_generator_pkg::*;

module traffic_generator_axi (
    input  logic        axi_clk,
    input  logic        axi_reset_n,

    // ========================================================================
    // CSR → AXI Command FIFO (read side, in axi_clk)
    // ========================================================================
    // The dcfifo presents the front entry on cmd_data whenever !cmd_rdempty;
    // asserting cmd_rdreq for one cycle advances q on the following edge. The
    // controller therefore INSPECTS cmd_data.kind combinationally to decide
    // whether to pop at all — that is how a STOP_BOTH is accepted mid-run while
    // a stray CONFIG stays queued instead of being silently dropped.
    input  tgen_cmd_t   cmd_data,
    input  logic        cmd_rdempty,
    output logic        cmd_rdreq,

    // ========================================================================
    // AXI → CSR Response FIFO (write side, in axi_clk)
    // ========================================================================
    output tgen_rsp_t   rsp_data,
    input  logic        rsp_wrfull,
    output logic        rsp_wrreq,

    // ========================================================================
    // Live status to CSR domain (single-bit, 2FF-synchronized in wrapper)
    // ========================================================================
    output logic        axi_engine_idle,

    // ========================================================================
    // AXI Manager Interface to CXL IP — port 1 (cafu2ip_aximm1)
    // ========================================================================
    output logic [11:0]  axi1_awid,
    output logic [63:0]  axi1_awaddr,
    output logic [9:0]   axi1_awlen,
    output logic [2:0]   axi1_awsize,
    output logic [1:0]   axi1_awburst,
    output logic [1:0]   axi1_awlock,
    output logic [3:0]   axi1_awcache,
    output logic [2:0]   axi1_awprot,
    output logic [3:0]   axi1_awqos,
    output logic [3:0]   axi1_awregion,
    output logic [6:0]   axi1_awuser,
    output logic [5:0]   axi1_awatop,
    output logic         axi1_awvalid,
    input  logic         axi1_awready,

    output logic [511:0] axi1_wdata,
    output logic [63:0]  axi1_wstrb,
    output logic         axi1_wlast,
    output logic         axi1_wuser,
    output logic         axi1_wvalid,
    input  logic         axi1_wready,

    input  logic [11:0]  axi1_bid,
    input  logic [1:0]   axi1_bresp,
    input  logic [3:0]   axi1_buser,
    input  logic         axi1_bvalid,
    output logic         axi1_bready,

    output logic [11:0]  axi1_arid,
    output logic [63:0]  axi1_araddr,
    output logic [9:0]   axi1_arlen,
    output logic [2:0]   axi1_arsize,
    output logic [1:0]   axi1_arburst,
    output logic [1:0]   axi1_arlock,
    output logic [3:0]   axi1_arcache,
    output logic [2:0]   axi1_arprot,
    output logic [3:0]   axi1_arqos,
    output logic [3:0]   axi1_arregion,
    output logic [5:0]   axi1_aruser,
    output logic         axi1_arvalid,
    input  logic         axi1_arready,

    input  logic [11:0]  axi1_rid,
    input  logic [511:0] axi1_rdata,
    input  logic [1:0]   axi1_rresp,
    input  logic         axi1_rlast,
    input  logic         axi1_ruser,
    input  logic         axi1_rvalid,
    output logic         axi1_rready,

    // ========================================================================
    // AXI Manager Interface to CXL IP — port 0 (cafu2ip_aximm0), stolen from
    // the vendor example AFU. Identical shape to axi1_*. Driven by its own
    // engine instance, which is idle (every valid constant 0) until the host
    // CONFIGs port 0 and STARTs.
    // ========================================================================
    output logic [11:0]  axi0_awid,
    output logic [63:0]  axi0_awaddr,
    output logic [9:0]   axi0_awlen,
    output logic [2:0]   axi0_awsize,
    output logic [1:0]   axi0_awburst,
    output logic [1:0]   axi0_awlock,
    output logic [3:0]   axi0_awcache,
    output logic [2:0]   axi0_awprot,
    output logic [3:0]   axi0_awqos,
    output logic [3:0]   axi0_awregion,
    output logic [6:0]   axi0_awuser,
    output logic [5:0]   axi0_awatop,
    output logic         axi0_awvalid,
    input  logic         axi0_awready,

    output logic [511:0] axi0_wdata,
    output logic [63:0]  axi0_wstrb,
    output logic         axi0_wlast,
    output logic         axi0_wuser,
    output logic         axi0_wvalid,
    input  logic         axi0_wready,

    input  logic [11:0]  axi0_bid,
    input  logic [1:0]   axi0_bresp,
    input  logic [3:0]   axi0_buser,
    input  logic         axi0_bvalid,
    output logic         axi0_bready,

    output logic [11:0]  axi0_arid,
    output logic [63:0]  axi0_araddr,
    output logic [9:0]   axi0_arlen,
    output logic [2:0]   axi0_arsize,
    output logic [1:0]   axi0_arburst,
    output logic [1:0]   axi0_arlock,
    output logic [3:0]   axi0_arcache,
    output logic [2:0]   axi0_arprot,
    output logic [3:0]   axi0_arqos,
    output logic [3:0]   axi0_arregion,
    output logic [5:0]   axi0_aruser,
    output logic         axi0_arvalid,
    input  logic         axi0_arready,

    input  logic [11:0]  axi0_rid,
    input  logic [511:0] axi0_rdata,
    input  logic [1:0]   axi0_rresp,
    input  logic         axi0_rlast,
    input  logic         axi0_ruser,
    input  logic         axi0_rvalid,
    output logic         axi0_rready,

    // ========================================================================
    // Unified-trace self-report: shared timebase in (axi_clk = ip2hdm_clk
    // domain), trace beats out to the wrapper's trace ring.
    // ========================================================================
    input  logic [TGEN_TRACE_TS_W-1:0] ts_now,
    input  logic                       global_running,
    output tgen_evt_t                  trace_evt,
    output logic                       trace_push,

    // ========================================================================
    // Batch-stats counter file readout (spec 2026-08-07-tgen-batch-stats).
    // ========================================================================
    input  logic        global_reset_strobe,        // axi_clk pulse (shared timeline reset)
    input  logic        bstat_clear_toggle_sync,    // 2FF-synced CSR toggles
    input  logic        bstat_shutter_toggle_sync,
    input  logic [5:0]  bstat_sel,                  // quasi-static (SDC-bounded)
    output logic [63:0] bstat_val,
    output logic [7:0]  bstat_seq_gray,

    // ========================================================================
    // Walker banks (spec §4/§5). Pure pass-through to the engines: the
    // container owns no walker state except the STEP edge detector below,
    // because the walker IS the engine's address source and every port's
    // walker is private, exactly like its cursor and its ID allocator.
    // ========================================================================
    // PACKED, for the reason spelled out on the CSR side of these ports.
    input  tgen_walk_bank_t [1:0] walk_bank,
    input  logic            [1:0] walk_step_toggle_sync,  // 2FF-synced in the wrapper
    output tgen_walk_rb_t   [1:0] walk_rb,
    // Partial-write strobe bank and W-handshake witness, one per port. Same
    // quasi-static contract as walk_bank / walk_rb (ds 2026-09-10 §3.1).
    input  tgen_pw_bank_t   [1:0] pw_bank,
    output tgen_pw_rb_t     [1:0] pw_rb,

    // ========================================================================
    // Global AXI outstanding window (device_admission ds 2026-09-08 §2).
    //
    // QUASI-STATIC IN, PACKED STATUS OUT. `cfg_window_n` crosses from the AVMM
    // domain as a held bus and is sampled only on a launch pulse from a
    // drained pool, so a CSR write can never reach the live comparison
    // mid-stream. `window_status` is the free-running counter view: it is
    // architecturally valid when the generator is stopped, which is where the
    // driver reads it, and every published occupancy number comes from BSTAT's
    // shuttered bank instead.
    // ========================================================================
    input  logic [15:0] cfg_window_n,
    output logic [63:0] window_status
);

    // ========================================================================
    // Global controller
    // ========================================================================
    // CTL_IDLE  — pop and dispatch commands. CONFIG_* completes here with no
    //             response, so DEVICE_READY never drops for an arming write.
    // CTL_START — one cycle; asserts start to every enabled engine on ONE edge.
    // CTL_RUN   — wait for every enabled engine to reach its terminal state.
    //             STOP_BOTH / RESET_BOTH are still accepted here.
    // CTL_PUSH  — push one aggregated response, then clear both engines.
    // CTL_RSTP  — push the is_reset_done response for RESET_BOTH.
    typedef enum logic [2:0] {
        CTL_IDLE,
        CTL_START,
        CTL_RUN,
        CTL_PUSH,
        CTL_RSTP
    } ctl_state_t;

    ctl_state_t ctl_state, ctl_state_next;

    logic [1:0] enabled;        // which ports the next START_BOTH runs
    logic [2:0] pending_status; // pre-computed status for a refusal path

    // ---- per-engine wiring -------------------------------------------------
    logic           eng_idle    [2];
    logic           eng_done    [2];
    logic           eng_exec    [2];
    logic           eng_waiting [2];
    logic           eng_fence   [2];
    logic           eng_launch_bad [2];   // guard verdict on the LATCHED config
    tgen_port_rsp_t eng_rsp     [2];

    logic eng_cfg_load [2];
    logic eng_start    [2];
    logic eng_stop     [2];
    logic eng_clear    [2];

    tgen_evt_t eng_trace_evt  [2];
    logic      eng_trace_push [2];

    // ---- walker STEP: toggle -> one-cycle pulse ----------------------------
    // Same mechanism as bstat_clear/shutter: the CSR side flips a level per
    // STEP write, the wrapper 2FF-syncs it, and this edge detector turns it
    // into a single axi_clk pulse. A level rather than a pulse because a
    // CSR-domain pulse could be missed entirely at 400 MHz vs 125 MHz.
    // The pulse is REGISTERED, not a bare XOR wired into the engine. `walk_step`
    // lands in the engine's `hs`, which feeds `grant` and `slot_valid`; a
    // combinational path from a synchronizer output into that node is the last
    // thing this design needs at 400 MHz, and one extra cycle of latency on a
    // host-paced single step costs nothing.
    logic [1:0] walk_step_d;
    logic [1:0] eng_walk_step;
    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            walk_step_d   <= 2'b00;
            eng_walk_step <= 2'b00;
        end else begin
            walk_step_d   <= walk_step_toggle_sync;
            eng_walk_step <= walk_step_toggle_sync ^ walk_step_d;
        end
    end

    // ---- command decode ----------------------------------------------------
    // cmd_data is the FIFO's front entry whenever !cmd_rdempty, so every term
    // below is valid to inspect BEFORE deciding to pop.
    wire cmd_avail = !cmd_rdempty;
    wire [2:0] cmd_kind = cmd_data.kind;

    wire cmd_is_cfg_p1  = cmd_avail && (cmd_kind == TGEN_CMD_CONFIG_P1);
    wire cmd_is_cfg_p0  = cmd_avail && (cmd_kind == TGEN_CMD_CONFIG_P0);
    wire cmd_is_legacy  = cmd_avail && (cmd_kind == TGEN_CMD_LAUNCH_LEGACY);
    wire cmd_is_start   = cmd_avail && (cmd_kind == TGEN_CMD_START_BOTH);
    wire cmd_is_stop    = cmd_avail && (cmd_kind == TGEN_CMD_STOP_BOTH);
    wire cmd_is_reset   = cmd_avail && (cmd_kind == TGEN_CMD_RESET_BOTH);

    // Ports this command would run. LAUNCH_LEGACY is port 1 alone, whatever
    // was armed before — that is the old ABI and it must not become
    // order-sensitive just because port 0 exists now.
    wire [1:0] start_set = cmd_is_legacy ? 2'b10 : enabled;

    // ---- launch guards -----------------------------------------------------
    // (a) The trace-ring guard. Not a dual-port-mode guard (those are gone with
    //     the shared FSM, plan §8): the trace ring physically accepts ONE beat
    //     per cycle, and two running engines are two independent beat sources.
    //     Refuse rather than silently drop a beat and hand the host a trace
    //     with holes in it.
    wire two_port_run = (start_set == 2'b11);

    // (b) The pressure guard (merged plan §6/§8). It needs TWO sources because
    //     the config reaches the engine at different times on the two paths:
    //       LAUNCH_LEGACY  — cfg_load pulses in THIS cycle, so the engine still
    //                        holds the PREVIOUS config. Judge cmd_data.cfg.
    //       START_BOTH     — the config was latched by an earlier CONFIG_P*
    //                        command, so the engine's own verdict is the
    //                        current one, per port.
    //     Evaluating the wrong one is not a style question: a legacy launch
    //     judged on the engine's stale config would refuse the wrong commands
    //     and admit bad ones.
    wire legacy_bad = cmd_is_legacy &&
                      tgen_cfg_launch_bad(cmd_data.cfg, global_running);
    wire p1_bad     = cmd_is_start && enabled[1] && eng_launch_bad[1];
    wire p0_bad     = cmd_is_start && enabled[0] && eng_launch_bad[0];

    // Refusal is decided in CTL_IDLE and routes IDLE -> CTL_PUSH, skipping
    // CTL_START entirely. That is what makes "no AR issued, no bstat task
    // launch counted" structural rather than a property to be re-checked:
    // bstat's task_launch IS (ctl_state == CTL_START).
    wire start_refused = (start_set == 2'b00) ||
                         (two_port_run && global_running) ||
                         legacy_bad || p1_bad || p0_bad;

    wire any_running = eng_exec[1] || eng_exec[0] ||
                       eng_waiting[1] || eng_waiting[0];
    // Terminal for the run: every enabled port is done (a disabled port is
    // vacuously done, so a single-port run does not wait on the idle engine).
    wire run_complete = (!enabled[1] || eng_done[1]) &&
                        (!enabled[0] || eng_done[0]);

    // ---- pop policy --------------------------------------------------------
    // IDLE pops anything. RUN pops ONLY stop/reset: a config arriving mid-run
    // would otherwise be applied to an engine that is about to be cleared, and
    // dropping it silently is worse than leaving it queued (the host is not
    // supposed to send one — DEVICE_READY is low — and the FIFO is 4 deep).
    assign cmd_rdreq = (ctl_state == CTL_IDLE) ? cmd_avail
                     : (ctl_state == CTL_RUN)  ? (cmd_is_stop || cmd_is_reset)
                     :                           1'b0;

    always_comb begin
        ctl_state_next = ctl_state;
        unique case (ctl_state)
            CTL_IDLE: begin
                if (cmd_is_reset)                    ctl_state_next = CTL_RSTP;
                else if (cmd_is_legacy || cmd_is_start)
                    ctl_state_next = start_refused ? CTL_PUSH : CTL_START;
                else if (cmd_is_stop)                ctl_state_next = CTL_PUSH;
                // CONFIG_* and an empty FIFO stay in IDLE.
            end
            CTL_START: ctl_state_next = CTL_RUN;
            CTL_RUN: begin
                if (cmd_is_reset)          ctl_state_next = CTL_RSTP;
                else if (run_complete)     ctl_state_next = CTL_PUSH;
            end
            CTL_PUSH: if (!rsp_wrfull) ctl_state_next = CTL_IDLE;
            CTL_RSTP: if (!rsp_wrfull) ctl_state_next = CTL_IDLE;
            default:  ctl_state_next = CTL_IDLE;
        endcase
    end

    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) ctl_state <= CTL_IDLE;
        else              ctl_state <= ctl_state_next;
    end

    // ---- enable set --------------------------------------------------------
    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            enabled        <= 2'b00;
            pending_status <= TASK_INVALID;
        end else begin
            if (ctl_state == CTL_IDLE) begin
                if (cmd_is_cfg_p1) enabled[1] <= 1'b1;
                if (cmd_is_cfg_p0) enabled[0] <= 1'b1;
                if (cmd_is_legacy) enabled    <= 2'b10;
                if (cmd_is_reset)  enabled    <= 2'b00;
                if ((cmd_is_legacy || cmd_is_start) && start_refused)
                    pending_status <= TASK_REFUSED;
                else if (cmd_is_legacy || cmd_is_start)
                    pending_status <= TASK_INVALID;
                else if (cmd_is_stop)
                    // A stop with nothing running is a no-op, not an error.
                    pending_status <= any_running ? TASK_INVALID : TASK_STOPPED;
            end
            if (ctl_state == CTL_RUN && cmd_is_reset) enabled <= 2'b00;
            // The enable set is consumed by the run it started; a new batch
            // must be re-armed, so a stale CONFIG can never leak into it.
            if (ctl_state == CTL_PUSH && !rsp_wrfull) enabled <= 2'b00;
        end
    end

    // ---- per-engine control pulses ----------------------------------------
    // All four are pure functions of the controller state, so both engines see
    // the SAME edge for start / stop / clear. This is the atomicity guarantee
    // in plan §2 — there is no second control path to skew against.
    always_comb begin
        for (int p = 0; p < 2; p++) begin
            eng_cfg_load[p] = 1'b0;
            eng_start[p]    = 1'b0;
            eng_stop[p]     = 1'b0;
            eng_clear[p]    = 1'b0;
        end
        if (ctl_state == CTL_IDLE) begin
            // CONFIG latches straight into the engine's own config registers:
            // the engine IS the per-port pending-config store, so there is no
            // second copy to drift.
            eng_cfg_load[1] = cmd_is_cfg_p1 || cmd_is_legacy;
            eng_cfg_load[0] = cmd_is_cfg_p0;
        end
        if (ctl_state == CTL_START) begin
            eng_start[1] = enabled[1];
            eng_start[0] = enabled[0];
        end
        if ((ctl_state == CTL_IDLE || ctl_state == CTL_RUN) && cmd_is_stop) begin
            eng_stop[1] = 1'b1;
            eng_stop[0] = 1'b1;
        end
        // Clear on the reset command, and after a completed batch so both
        // engines return to IDLE with counters zeroed (ID allocators survive).
        if (ctl_state == CTL_RSTP || (ctl_state == CTL_PUSH && !rsp_wrfull)) begin
            eng_clear[1] = 1'b1;
            eng_clear[0] = 1'b1;
        end
    end

    // ---- response ----------------------------------------------------------
    // A refusal is reported on the aggregate only: no engine ran, so both
    // per-port records are whatever the engines hold (INVALID after a clear).
    wire [2:0] agg_status = (pending_status != TASK_INVALID)
                          ? pending_status
                          : tgen_agg_status(eng_rsp[1].status, eng_rsp[0].status);

    always_comb begin
        rsp_data               = '0;
        rsp_data.is_reset_done = (ctl_state == CTL_RSTP);
        rsp_data.status        = (ctl_state == CTL_RSTP) ? TASK_INVALID : agg_status;
        rsp_data.p1            = eng_rsp[1];
        rsp_data.p0            = eng_rsp[0];
    end

    assign rsp_wrreq = (ctl_state == CTL_PUSH || ctl_state == CTL_RSTP) &&
                       !rsp_wrfull;

    assign axi_engine_idle = (ctl_state == CTL_IDLE) && eng_idle[1] && eng_idle[0];

    // ========================================================================
    // Engine instances
    // ========================================================================
    // cfg_in is the command payload, shared combinationally: only the engine
    // whose cfg_load pulses this cycle latches it.
    traffic_generator_engine u_eng1 (
        .axi_clk (axi_clk), .axi_reset_n (axi_reset_n),
        .cfg_in (cmd_data.cfg),
        .cfg_load (eng_cfg_load[1]), .start (eng_start[1]),
        .stop (eng_stop[1]), .clear (eng_clear[1]),
        .idle (eng_idle[1]), .done (eng_done[1]),
        .exec (eng_exec[1]), .waiting (eng_waiting[1]),
        .in_fence_o (eng_fence[1]), .launch_bad (eng_launch_bad[1]),
        .port_rsp (eng_rsp[1]),

        .axi_awid (axi1_awid), .axi_awaddr (axi1_awaddr),
        .axi_awlen (axi1_awlen), .axi_awsize (axi1_awsize),
        .axi_awburst (axi1_awburst), .axi_awlock (axi1_awlock),
        .axi_awcache (axi1_awcache), .axi_awprot (axi1_awprot),
        .axi_awqos (axi1_awqos), .axi_awregion (axi1_awregion),
        .axi_awuser (axi1_awuser), .axi_awatop (axi1_awatop),
        .axi_awvalid (axi1_awvalid), .axi_awready (axi1_awready),
        .axi_wdata (axi1_wdata), .axi_wstrb (axi1_wstrb),
        .axi_wlast (axi1_wlast), .axi_wuser (axi1_wuser),
        .axi_wvalid (axi1_wvalid), .axi_wready (axi1_wready),
        .axi_bid (axi1_bid), .axi_bresp (axi1_bresp), .axi_buser (axi1_buser),
        .axi_bvalid (axi1_bvalid), .axi_bready (axi1_bready),
        .axi_arid (axi1_arid), .axi_araddr (axi1_araddr),
        .axi_arlen (axi1_arlen), .axi_arsize (axi1_arsize),
        .axi_arburst (axi1_arburst), .axi_arlock (axi1_arlock),
        .axi_arcache (axi1_arcache), .axi_arprot (axi1_arprot),
        .axi_arqos (axi1_arqos), .axi_arregion (axi1_arregion),
        .axi_aruser (axi1_aruser),
        .axi_arvalid (axi1_arvalid), .axi_arready (axi1_arready),
        .axi_rid (axi1_rid), .axi_rdata (axi1_rdata), .axi_rresp (axi1_rresp),
        .axi_rlast (axi1_rlast), .axi_ruser (axi1_ruser),
        .axi_rvalid (axi1_rvalid), .axi_rready (axi1_rready),

        .win_req (eng_win_req[1]), .win_grant (eng_win_grant[1]),
        .win_bypass (win_bypass),

        .ts_now (ts_now), .global_running (global_running),
        .trace_evt (eng_trace_evt[1]), .trace_push (eng_trace_push[1]),

        .walk_bank (walk_bank[1]), .walk_step (eng_walk_step[1]),
        .walk_rb (walk_rb[1]),

        .pw_bank (pw_bank[1]), .pw_rb (pw_rb[1])
    );

    traffic_generator_engine u_eng0 (
        .axi_clk (axi_clk), .axi_reset_n (axi_reset_n),
        .cfg_in (cmd_data.cfg),
        .cfg_load (eng_cfg_load[0]), .start (eng_start[0]),
        .stop (eng_stop[0]), .clear (eng_clear[0]),
        .idle (eng_idle[0]), .done (eng_done[0]),
        .exec (eng_exec[0]), .waiting (eng_waiting[0]),
        .in_fence_o (eng_fence[0]), .launch_bad (eng_launch_bad[0]),
        .port_rsp (eng_rsp[0]),

        .axi_awid (axi0_awid), .axi_awaddr (axi0_awaddr),
        .axi_awlen (axi0_awlen), .axi_awsize (axi0_awsize),
        .axi_awburst (axi0_awburst), .axi_awlock (axi0_awlock),
        .axi_awcache (axi0_awcache), .axi_awprot (axi0_awprot),
        .axi_awqos (axi0_awqos), .axi_awregion (axi0_awregion),
        .axi_awuser (axi0_awuser), .axi_awatop (axi0_awatop),
        .axi_awvalid (axi0_awvalid), .axi_awready (axi0_awready),
        .axi_wdata (axi0_wdata), .axi_wstrb (axi0_wstrb),
        .axi_wlast (axi0_wlast), .axi_wuser (axi0_wuser),
        .axi_wvalid (axi0_wvalid), .axi_wready (axi0_wready),
        .axi_bid (axi0_bid), .axi_bresp (axi0_bresp), .axi_buser (axi0_buser),
        .axi_bvalid (axi0_bvalid), .axi_bready (axi0_bready),
        .axi_arid (axi0_arid), .axi_araddr (axi0_araddr),
        .axi_arlen (axi0_arlen), .axi_arsize (axi0_arsize),
        .axi_arburst (axi0_arburst), .axi_arlock (axi0_arlock),
        .axi_arcache (axi0_arcache), .axi_arprot (axi0_arprot),
        .axi_arqos (axi0_arqos), .axi_arregion (axi0_arregion),
        .axi_aruser (axi0_aruser),
        .axi_arvalid (axi0_arvalid), .axi_arready (axi0_arready),
        .axi_rid (axi0_rid), .axi_rdata (axi0_rdata), .axi_rresp (axi0_rresp),
        .axi_rlast (axi0_rlast), .axi_ruser (axi0_ruser),
        .axi_rvalid (axi0_rvalid), .axi_rready (axi0_rready),

        .win_req (eng_win_req[0]), .win_grant (eng_win_grant[0]),
        .win_bypass (win_bypass),

        .ts_now (ts_now), .global_running (global_running),
        .trace_evt (eng_trace_evt[0]), .trace_push (eng_trace_push[0]),

        .walk_bank (walk_bank[0]), .walk_step (eng_walk_step[0]),
        .walk_rb (walk_rb[0]),

        .pw_bank (pw_bank[0]), .pw_rb (pw_rb[0])
    );

    // ---- trace arbitration -------------------------------------------------
    // Port 1 wins. The two-port guard above means only one engine can be
    // running while a trace is armed, so this never actually drops a beat; it
    // exists so the ring's one-beat-per-cycle contract holds structurally.
    assign trace_push = eng_trace_push[1] || eng_trace_push[0];
    assign trace_evt  = eng_trace_push[1] ? eng_trace_evt[1] : eng_trace_evt[0];

    // ========================================================================
    // Batch stats
    // ========================================================================
    // FSM residency is reported at the CONTROLLER level and is one-hot by
    // construction, so st_idle + st_exec + st_wait + st_push == bat_cycles
    // still holds with two engines (the identity bstat_tb checks every phase).
    wire bs_exec = eng_exec[1] || eng_exec[0];
    wire bs_wait = !bs_exec && (eng_waiting[1] || eng_waiting[0]);
    wire bs_push = !bs_exec && !bs_wait &&
                   (ctl_state == CTL_PUSH || ctl_state == CTL_RSTP);
    wire bs_idle = !bs_exec && !bs_wait && !bs_push;

    wire bstat_disarm_strobe = global_reset_strobe ||
                               (ctl_state == CTL_IDLE && cmd_is_reset);

    logic bstat_clr_t_d, bstat_sht_t_d;
    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n) begin
            bstat_clr_t_d <= 1'b0;
            bstat_sht_t_d <= 1'b0;
        end else begin
            bstat_clr_t_d <= bstat_clear_toggle_sync;
            bstat_sht_t_d <= bstat_shutter_toggle_sync;
        end
    end
    wire bstat_clear_strobe   = bstat_clear_toggle_sync   ^ bstat_clr_t_d;
    wire bstat_shutter_strobe = bstat_shutter_toggle_sync ^ bstat_sht_t_d;

    // ========================================================================
    // Global outstanding-window limiter
    // ========================================================================
    // Sits BESIDE the engines, not in their datapath: it never touches an AXI
    // payload and never blocks a response channel. It observes the four
    // handshakes, hands out credits, and exports the cycle attribution that
    // makes "the IP refused" and "the window refused" separable -- the ds's
    // §6 warning is that a window gate hides IP stall, so a run that cannot
    // tell them apart cannot name a bottleneck at all.
    //
    // Barrier AWs are excluded from aw_fire because the engine issues them
    // without consulting the credit gate; counting them in `outstanding`
    // without a matching reservation would break O + R <= N.
    logic [1:0]  eng_win_req, eng_win_grant;
    logic        win_bypass;
    logic [1:0]  win_blocked, win_other_idle, win_prod_idle;
    logic [15:0] win_o, win_r, win_imax;
    logic        win_underflow, win_drained;

    traffic_generator_window #(.NPORT(2)) u_window (
        .axi_clk (axi_clk), .axi_reset_n (axi_reset_n),
        .cfg_max_outstanding (cfg_window_n),
        .cfg_latch (ctl_state == CTL_START),
        .win_req (eng_win_req), .win_grant (eng_win_grant),
        .win_bypass (win_bypass),
        .ar_fire ({axi1_arvalid && axi1_arready, axi0_arvalid && axi0_arready}),
        .aw_fire ({axi1_awvalid && axi1_awready && !eng_fence[1],
                   axi0_awvalid && axi0_awready && !eng_fence[0]}),
        .r_last_fire ({axi1_rvalid && axi1_rready && axi1_rlast,
                       axi0_rvalid && axi0_rready && axi0_rlast}),
        .b_fire ({axi1_bvalid && axi1_bready && !eng_fence[1],
                  axi0_bvalid && axi0_bready && !eng_fence[0]}),
        .addr_valid ({axi1_arvalid || (axi1_awvalid && !eng_fence[1]),
                      axi0_arvalid || (axi0_awvalid && !eng_fence[0])}),
        .outstanding (win_o), .reserved (win_r), .interval_max (win_imax),
        .underflow (win_underflow), .drained (win_drained),
        .window_blocked (win_blocked), .limiter_other_idle (win_other_idle),
        .producer_idle (win_prod_idle),
        .interval_clear (bstat_clear_strobe)
    );

    assign window_status = tgen_window_status_pack(win_o, win_r, win_imax,
                                                   win_underflow, win_drained);

    traffic_generator_bstat u_bstat (
        .axi_clk          (axi_clk),
        .axi_reset_n      (axi_reset_n),
        .clear_arm_strobe (bstat_clear_strobe),
        .shutter_strobe   (bstat_shutter_strobe),
        .disarm_strobe    (bstat_disarm_strobe),
        .in_idle          (bs_idle),
        .in_exec          (bs_exec),
        .in_wait          (bs_wait),
        .in_push          (bs_push),
        // PER-PORT now: each engine has its own fence sub-state, and the
        // barrier exclusion in ops_issued/ops_done has to follow the port that
        // is actually fencing.
        .in_fence         ({eng_fence[1], eng_fence[0]}),
        .task_launch      (ctl_state == CTL_START),
        .task_done_push   (rsp_wrreq),
        .cmd_rdempty      (cmd_rdempty),
        .ch_ar_valid ({axi1_arvalid, axi0_arvalid}),
        .ch_ar_ready ({axi1_arready, axi0_arready}),
        .ch_aw_valid ({axi1_awvalid, axi0_awvalid}),
        .ch_aw_ready ({axi1_awready, axi0_awready}),
        .ch_w_valid  ({axi1_wvalid,  axi0_wvalid}),
        .ch_w_ready  ({axi1_wready,  axi0_wready}),
        .ch_r_valid  ({axi1_rvalid,  axi0_rvalid}),
        .ch_r_ready  ({axi1_rready,  axi0_rready}),
        .ch_r_last   ({axi1_rlast,   axi0_rlast}),
        .ch_b_valid  ({axi1_bvalid,  axi0_bvalid}),
        .ch_b_ready  ({axi1_bready,  axi0_bready}),
        .win_blocked (win_blocked),
        .win_other_idle (win_other_idle),
        .win_prod_idle (win_prod_idle),
        .win_o_now   (win_o),
        .win_r_now   (win_r),
        .win_underflow (win_underflow),
        .sel         (bstat_sel),
        .sel_val     (bstat_val),
        .seq_gray    (bstat_seq_gray)
    );

endmodule : traffic_generator_axi
