/*
* Cache Line Status Tracker Monitor
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 10/21/2025
*
* Snoops 4 CLST AXI-ST channels (axistd0, axistd1, axisth0, axisth1), buffers
* each accepted beat in a per-channel ring buffer, and exposes per-channel
* control / status / data / debug registers to the host over AVMM.
*
* Global register block (CLST_GLOBAL_START = 0x080):
*   +0x00 [WO] CLST_GLOBAL_CTRL    {NOP, START, STOP, RESET} broadcast
*   +0x08 [RO] CLST_GLOBAL_STATUS  [0] running (any channel capturing)
*   +0x10 [RO] CLST_GLOBAL_TIMER   live shared 48-bit st_clk timestamp
*   +0x18 [RW] CLST_GLOBAL_FILT_CTRL  [0] addr_filter_en, [1] noise_filter_en
*   +0x20 [RW] CLST_GLOBAL_FILT_START [51:0] window start (64 B-aligned byte addr)
*   +0x28 [RW] CLST_GLOBAL_FILT_LEN   [31:0] window length in cache lines
*
* A global ingress filter (shared by all channels) drops beats at push time so
* filtered traffic never consumes ring-buffer space (and is not counted as an
* overflow drop). A beat is captured iff it is in the address window (when
* addr_filter_en) AND not noise (when noise_filter_en); noise = IP cache
* uninvolved (ip_orig==ip_final==Invalid). All filters default off at reset.
*
* Per-channel register layout (64 B stride, channel index = address[7:6]):
*   +0x00 [WO] CLST_MONITOR_CTRL   {NOP, START, STOP, RESET}
*   +0x08 [RO] CLST_MONITOR_STATUS [2:0] state · [8] beat_valid · [63:32] beat_seq
*   +0x10 [RO] tdata_raw_lo
*   +0x18 [RO] tdata_raw_hi        {timestamp[47:0], 8'h0, tdata[71:64]}
*   +0x20 [RO] dbq_data            {dbq_data_1, dbq_data_0}
*   +0x28 [WO] CLST_BEAT_DONE      host writes 1 to release the current beat
*   +0x30 [RO] CLST_DBG_RB         ringbuf occupancy / full / empty / drop count
*   +0x38 [RO] CLST_DBG_FSM        FSM state / push count / pop count
*
* The shared 48-bit timer lives in the st_clk domain, resets on global
* START/RESET, and is sampled into every beat at push time so timestamps
* are directly comparable across channels for global reordering.
*/
`timescale 1ns/1ps
import avmm_arb_pkg::*;
import clst_monitor_pkg::*;
module clst_monitor(
    // ================== ip clst signals ==================
    // axist<d,h><0,1> : d for device, h for host, 0 for slice-0, 1 for slice-1
    input  logic                        ip2cafu_axistd0_tvalid,
    input  logic  [71:0]                ip2cafu_axistd0_tdata,
    input  logic  [8:0]                 ip2cafu_axistd0_tstrb,
    input  logic  [2:0]                 ip2cafu_axistd0_tdest,
    input  logic  [8:0]                 ip2cafu_axistd0_tkeep,
    input  logic                        ip2cafu_axistd0_tlast,
    input  logic  [7:0]                 ip2cafu_axistd0_tid,
    input  logic  [7:0]                 ip2cafu_axistd0_tuser,
    input  logic                        cafu2ip_axistd0_tready,
    input  logic                        ip2cafu_axisth0_tvalid,
    input  logic  [71:0]                ip2cafu_axisth0_tdata,
    input  logic  [8:0]                 ip2cafu_axisth0_tstrb,
    input  logic  [2:0]                 ip2cafu_axisth0_tdest,
    input  logic  [8:0]                 ip2cafu_axisth0_tkeep,
    input  logic                        ip2cafu_axisth0_tlast,
    input  logic  [7:0]                 ip2cafu_axisth0_tid,
    input  logic  [7:0]                 ip2cafu_axisth0_tuser,
    input  logic                        cafu2ip_axisth0_tready,

    input  logic                        ip2cafu_axistd1_tvalid,
    input  logic  [71:0]                ip2cafu_axistd1_tdata,
    input  logic  [8:0]                 ip2cafu_axistd1_tstrb,
    input  logic  [2:0]                 ip2cafu_axistd1_tdest,
    input  logic  [8:0]                 ip2cafu_axistd1_tkeep,
    input  logic                        ip2cafu_axistd1_tlast,
    input  logic  [7:0]                 ip2cafu_axistd1_tid,
    input  logic  [7:0]                 ip2cafu_axistd1_tuser,
    input  logic                        cafu2ip_axistd1_tready,
    input  logic                        ip2cafu_axisth1_tvalid,
    input  logic  [71:0]                ip2cafu_axisth1_tdata,
    input  logic  [8:0]                 ip2cafu_axisth1_tstrb,
    input  logic  [2:0]                 ip2cafu_axisth1_tdest,
    input  logic  [8:0]                 ip2cafu_axisth1_tkeep,
    input  logic                        ip2cafu_axisth1_tlast,
    input  logic  [7:0]                 ip2cafu_axisth1_tid,
    input  logic  [7:0]                 ip2cafu_axisth1_tuser,
    input  logic                        cafu2ip_axisth1_tready,

    // ================== clocks / resets ==================
    // clk/reset_n: CSR/AVMM clock domain.
    // st_clk/st_reset_n: CLST AXI-ST clock domain from the CXL IP.
    input                               clk,
    input                               reset_n,
    input                               st_clk,
    input                               st_reset_n,

    // ================== avmm slave ==================
    input  logic [63:0]                 writedata,
    input  logic                        read,
    input  logic                        write,
    input  logic [7:0]                  byteenable,
    output logic [63:0]                 readdata,
    output logic                        readdatavalid,
    input  logic [31:0]                 address,
    input  logic                        poison,
    output logic                        waitrequest,

    // ================== shared timebase exports ==================
    // Unified event trace: the 48-bit shared timer and global run-control live
    // here; export them to hdm_monitor and the traffic_generator trace ring.
    // All in the st_clk (= ip2hdm_clk = axi_clk) domain, so the new monitors
    // stamp beats with ZERO CDC. See
    // doc/specs/done/2026-06-26-unified-event-trace-fpga.md.
    output logic [CLST_TS_W-1:0]        ts_now,              // live shared timer
    output logic                        global_running,      // high between START/STOP
    output logic                        global_reset_strobe  // 1-cyc pulse when timeline zeroes
);

    // ========================================================================
    // Per-channel signal collation (index 0..3 = std0, std1, sth0, sth1)
    // The struct packing happens inside the generate block below so each
    // channel can stamp its beat with the live shared cycle counter.
    // ========================================================================
    wire        ip_valid    [CLST_NUM_CH];
    wire        cafu_ready  [CLST_NUM_CH];
    logic [71:0] ip_tdata   [CLST_NUM_CH];
    logic [8:0]  ip_tstrb   [CLST_NUM_CH];
    logic [2:0]  ip_tdest   [CLST_NUM_CH];
    logic [8:0]  ip_tkeep   [CLST_NUM_CH];
    logic        ip_tlast   [CLST_NUM_CH];
    logic [7:0]  ip_tid     [CLST_NUM_CH];
    logic [7:0]  ip_tuser   [CLST_NUM_CH];

    assign ip_valid[0]   = ip2cafu_axistd0_tvalid;
    assign cafu_ready[0] = cafu2ip_axistd0_tready;
    assign ip_tdata[0]   = ip2cafu_axistd0_tdata;
    assign ip_tstrb[0]   = ip2cafu_axistd0_tstrb;
    assign ip_tdest[0]   = ip2cafu_axistd0_tdest;
    assign ip_tkeep[0]   = ip2cafu_axistd0_tkeep;
    assign ip_tlast[0]   = ip2cafu_axistd0_tlast;
    assign ip_tid[0]     = ip2cafu_axistd0_tid;
    assign ip_tuser[0]   = ip2cafu_axistd0_tuser;

    assign ip_valid[1]   = ip2cafu_axistd1_tvalid;
    assign cafu_ready[1] = cafu2ip_axistd1_tready;
    assign ip_tdata[1]   = ip2cafu_axistd1_tdata;
    assign ip_tstrb[1]   = ip2cafu_axistd1_tstrb;
    assign ip_tdest[1]   = ip2cafu_axistd1_tdest;
    assign ip_tkeep[1]   = ip2cafu_axistd1_tkeep;
    assign ip_tlast[1]   = ip2cafu_axistd1_tlast;
    assign ip_tid[1]     = ip2cafu_axistd1_tid;
    assign ip_tuser[1]   = ip2cafu_axistd1_tuser;

    assign ip_valid[2]   = ip2cafu_axisth0_tvalid;
    assign cafu_ready[2] = cafu2ip_axisth0_tready;
    assign ip_tdata[2]   = ip2cafu_axisth0_tdata;
    assign ip_tstrb[2]   = ip2cafu_axisth0_tstrb;
    assign ip_tdest[2]   = ip2cafu_axisth0_tdest;
    assign ip_tkeep[2]   = ip2cafu_axisth0_tkeep;
    assign ip_tlast[2]   = ip2cafu_axisth0_tlast;
    assign ip_tid[2]     = ip2cafu_axisth0_tid;
    assign ip_tuser[2]   = ip2cafu_axisth0_tuser;

    assign ip_valid[3]   = ip2cafu_axisth1_tvalid;
    assign cafu_ready[3] = cafu2ip_axisth1_tready;
    assign ip_tdata[3]   = ip2cafu_axisth1_tdata;
    assign ip_tstrb[3]   = ip2cafu_axisth1_tstrb;
    assign ip_tdest[3]   = ip2cafu_axisth1_tdest;
    assign ip_tkeep[3]   = ip2cafu_axisth1_tkeep;
    assign ip_tlast[3]   = ip2cafu_axisth1_tlast;
    assign ip_tid[3]     = ip2cafu_axisth1_tid;
    assign ip_tuser[3]   = ip2cafu_axisth1_tuser;

    // ========================================================================
    // AVMM write decode (global broadcast + per-channel strobes)
    // ========================================================================
    wire in_ch_range     = (address[31:0] >= CLST_DATA_START) &&
                           (address[31:0] <  CLST_DATA_END);
    wire in_global_range = (address[31:0] >= CLST_GLOBAL_START) &&
                           (address[31:0] <  CLST_GLOBAL_END);
    wire [1:0] ch_sel    = address[7:6];
    wire [5:0] off       = address[5:0];
    wire [6:0] global_off = address[6:0];
    clst_ctrl_cmd_e cmd;
    assign cmd = clst_ctrl_cmd_e'(writedata[1:0]);

    logic [CLST_NUM_CH-1:0] ctrl_we;
    logic [CLST_NUM_CH-1:0] beat_done_we;
    logic                   global_ctrl_we;
    logic                   global_filt_ctrl_we;
    logic                   global_filt_start_we;
    logic                   global_filt_len_we;
    clst_ctrl_cmd_e         global_cmd;
    assign global_cmd = clst_ctrl_cmd_e'(writedata[1:0]);
    always_comb begin
        ctrl_we              = '0;
        beat_done_we         = '0;
        global_ctrl_we       = 1'b0;
        global_filt_ctrl_we  = 1'b0;
        global_filt_start_we = 1'b0;
        global_filt_len_we   = 1'b0;
        if (write && ~poison && byteenable[0]) begin
            if (in_ch_range) begin
                unique case (off)
                    CLST_OFF_CTRL:      ctrl_we[ch_sel]      = 1'b1;
                    CLST_OFF_BEAT_DONE: beat_done_we[ch_sel] = (writedata[0] == 1'b1);
                    default: ; // RO offsets ignored
                endcase
            end else if (in_global_range) begin
                unique case (global_off)
                    CLST_OFF_GLOBAL_CTRL:       global_ctrl_we       = 1'b1;
                    CLST_OFF_GLOBAL_FILT_CTRL:  global_filt_ctrl_we  = 1'b1;
                    CLST_OFF_GLOBAL_FILT_START: global_filt_start_we = 1'b1;
                    CLST_OFF_GLOBAL_FILT_LEN:   global_filt_len_we   = 1'b1;
                    default: ; // RO offsets ignored
                endcase
            end
        end
    end

    // Effective per-channel CTRL strobe = local write OR global broadcast.
    // When the global write fires, the same cmd reaches all 4 channels in
    // the same CSR cycle, so their CDC toggles flip together.
    wire [CLST_NUM_CH-1:0]  eff_ctrl_we;
    clst_ctrl_cmd_e         eff_cmd [CLST_NUM_CH];
    generate
        for (genvar gi = 0; gi < CLST_NUM_CH; gi++) begin : eff_ctrl_gen
            assign eff_ctrl_we[gi] = ctrl_we[gi] | global_ctrl_we;
            assign eff_cmd[gi]     = global_ctrl_we ? global_cmd : cmd;
        end
    endgenerate

    // ========================================================================
    // Per-channel state, registers, and CLST-domain CDC FIFOs
    // ========================================================================
    clst_status_e               state                [CLST_NUM_CH];
    logic [CLST_NUM_CH-1:0]     capture_enable_csr;
    logic [CLST_NUM_CH-1:0]     start_toggle_csr;
    logic [CLST_NUM_CH-1:0]     reset_toggle_csr;
    logic [CLST_NUM_CH-1:0]     beat_valid;
    logic [CLST_BEAT_SEQ_W-1:0] beat_seq             [CLST_NUM_CH];
    clst_regs_t                 latched              [CLST_NUM_CH];
    logic [31:0]                pop_count            [CLST_NUM_CH];

    logic [CLST_NUM_CH-1:0]     fifo_push_vld;
    logic [CLST_NUM_CH-1:0]     fifo_push_rdy;
    logic [CLST_NUM_CH-1:0]     fifo_pop_vld;
    logic [CLST_NUM_CH-1:0]     fifo_pop_rdy;
    logic [CLST_NUM_CH-1:0]     fifo_empty;
    logic [CLST_NUM_CH-1:0]     fifo_full;
    clst_regs_t                 fifo_data_out        [CLST_NUM_CH];
    logic [RING_BUFF_SIZE_W:0]  fifo_occupancy       [CLST_NUM_CH];
    logic [CLST_NUM_CH-1:0]     flush_fifo;

    logic [23:0]                push_count_st        [CLST_NUM_CH];
    logic [23:0]                push_count_csr       [CLST_NUM_CH];
    logic [7:0]                 overflow_drop_st     [CLST_NUM_CH];
    logic [7:0]                 overflow_drop_csr    [CLST_NUM_CH];
    logic [CLST_NUM_CH-1:0]     overflow_st;
    logic [CLST_NUM_CH-1:0]     overflow_csr;
    clst_regs_t                 ringbuf_data_in      [CLST_NUM_CH];

    // ========================================================================
    // Global shared cycle counter (st_clk domain)
    //
    // Resets to 0 on st_reset_n / on any global START or RESET (after CDC).
    // Increments while global_running_st is high. Sampled into every beat
    // at push time so timestamps are directly comparable across channels.
    // ========================================================================
    logic global_running_csr;
    logic global_start_toggle_csr;
    logic global_reset_toggle_csr;

    always_ff @(posedge clk) begin
        if (!reset_n) begin
            global_running_csr      <= 1'b0;
            global_start_toggle_csr <= 1'b0;
            global_reset_toggle_csr <= 1'b0;
        end else if (global_ctrl_we) begin
            unique case (global_cmd)
                CLST_CMD_START: begin
                    global_running_csr      <= 1'b1;
                    global_start_toggle_csr <= ~global_start_toggle_csr;
                end
                CLST_CMD_STOP: begin
                    global_running_csr      <= 1'b0;
                end
                CLST_CMD_RESET: begin
                    global_running_csr      <= 1'b0;
                    global_reset_toggle_csr <= ~global_reset_toggle_csr;
                end
                default: ;
            endcase
        end
    end

    // ========================================================================
    // Global ingress-filter configuration (CSR domain)
    //
    // Quasi-static: written by the host (ideally before global START) and read
    // back for debug. A toggle flips on any filter write so the st_clk domain
    // can latch the whole config atomically (see CDC below).
    // ========================================================================
    logic                          filt_addr_en_csr;
    logic                          filt_noise_en_csr;
    logic [CLST_FILT_START_W-1:0]  filt_start_csr;
    logic [CLST_FILT_LEN_W-1:0]    filt_len_csr;
    logic                          filt_cfg_toggle_csr;

    always_ff @(posedge clk) begin
        if (!reset_n) begin
            filt_addr_en_csr    <= 1'b0;
            filt_noise_en_csr   <= 1'b0;
            filt_start_csr      <= '0;
            filt_len_csr        <= '0;
            filt_cfg_toggle_csr <= 1'b0;
        end else begin
            if (global_filt_ctrl_we) begin
                filt_addr_en_csr  <= writedata[CLST_FILT_CTRL_ADDR_EN_BIT];
                filt_noise_en_csr <= writedata[CLST_FILT_CTRL_NOISE_EN_BIT];
            end
            if (global_filt_start_we)
                filt_start_csr <= writedata[CLST_FILT_START_W-1:0];
            if (global_filt_len_we)
                filt_len_csr   <= writedata[CLST_FILT_LEN_W-1:0];
            if (global_filt_ctrl_we | global_filt_start_we | global_filt_len_we)
                filt_cfg_toggle_csr <= ~filt_cfg_toggle_csr;
        end
    end

    logic global_running_meta, global_running_st;
    logic global_start_meta, global_start_st, global_start_st_d;
    logic global_reset_meta, global_reset_st, global_reset_st_d;
    always_ff @(posedge st_clk or negedge st_reset_n) begin
        if (!st_reset_n) begin
            global_running_meta <= 1'b0;
            global_running_st   <= 1'b0;
            global_start_meta   <= 1'b0;
            global_start_st     <= 1'b0;
            global_start_st_d   <= 1'b0;
            global_reset_meta   <= 1'b0;
            global_reset_st     <= 1'b0;
            global_reset_st_d   <= 1'b0;
        end else begin
            global_running_meta <= global_running_csr;
            global_running_st   <= global_running_meta;
            global_start_meta   <= global_start_toggle_csr;
            global_start_st     <= global_start_meta;
            global_start_st_d   <= global_start_st;
            global_reset_meta   <= global_reset_toggle_csr;
            global_reset_st     <= global_reset_meta;
            global_reset_st_d   <= global_reset_st;
        end
    end

    wire global_start_pulse_st = global_start_st ^ global_start_st_d;
    wire global_reset_pulse_st = global_reset_st ^ global_reset_st_d;

    logic [CLST_TS_W-1:0] cycle_counter_st;
    always_ff @(posedge st_clk or negedge st_reset_n) begin
        if (!st_reset_n)
            cycle_counter_st <= '0;
        else if (global_reset_pulse_st || global_start_pulse_st)
            cycle_counter_st <= '0;
        else if (global_running_st)
            cycle_counter_st <= cycle_counter_st + 1'b1;
    end

    // ---- Shared timebase exports (st_clk domain) for the HDM + TGEN trace
    // monitors. The strobe fires whenever the shared timeline re-zeroes
    // (global RESET or START), so their rings clear in lockstep with CLST. ----
    assign ts_now              = cycle_counter_st;
    assign global_running      = global_running_st;
    assign global_reset_strobe = global_reset_pulse_st | global_start_pulse_st;

    // ========================================================================
    // Filter config CDC: CSR -> st_clk via toggle handshake.
    //
    // The toggle is 2-FF synchronized; on its edge the (long-stable) multi-bit
    // config words are latched atomically into the st_clk domain, so there is
    // no bit-skew even if the host reconfigures while capturing. Program the
    // filter before global START for deterministic, beat-aligned results.
    // ========================================================================
    logic filt_cfg_meta, filt_cfg_st, filt_cfg_st_d;
    logic                          filt_addr_en_st;
    logic                          filt_noise_en_st;
    logic [CLST_FILT_START_W-1:0]  filt_start_st;
    logic [CLST_FILT_LEN_W-1:0]    filt_len_st;
    always_ff @(posedge st_clk or negedge st_reset_n) begin
        if (!st_reset_n) begin
            filt_cfg_meta    <= 1'b0;
            filt_cfg_st      <= 1'b0;
            filt_cfg_st_d    <= 1'b0;
            filt_addr_en_st  <= 1'b0;
            filt_noise_en_st <= 1'b0;
            filt_start_st    <= '0;
            filt_len_st      <= '0;
        end else begin
            filt_cfg_meta <= filt_cfg_toggle_csr;
            filt_cfg_st   <= filt_cfg_meta;
            filt_cfg_st_d <= filt_cfg_st;
            if (filt_cfg_st ^ filt_cfg_st_d) begin
                filt_addr_en_st  <= filt_addr_en_csr;
                filt_noise_en_st <= filt_noise_en_csr;
                filt_start_st    <= filt_start_csr;
                filt_len_st      <= filt_len_csr;
            end
        end
    end

    // Gray-coded CDC of the monotonic timer into the CSR domain for live
    // readback. Gray ensures the sampled word is at most one count off the
    // true value during a metastable transition, never garbage.
    function automatic logic [CLST_TS_W-1:0] bin2gray_ts(input logic [CLST_TS_W-1:0] b);
        return (b >> 1) ^ b;
    endfunction
    function automatic logic [CLST_TS_W-1:0] gray2bin_ts(input logic [CLST_TS_W-1:0] g);
        logic [CLST_TS_W-1:0] b;
        b[CLST_TS_W-1] = g[CLST_TS_W-1];
        for (int k = CLST_TS_W - 2; k >= 0; k--)
            b[k] = b[k+1] ^ g[k];
        return b;
    endfunction

    logic [CLST_TS_W-1:0] cycle_counter_gray_st;
    always_ff @(posedge st_clk or negedge st_reset_n) begin
        if (!st_reset_n) cycle_counter_gray_st <= '0;
        else             cycle_counter_gray_st <= bin2gray_ts(cycle_counter_st);
    end

    logic [CLST_TS_W-1:0] cycle_counter_gray_meta, cycle_counter_gray_csr_raw;
    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            cycle_counter_gray_meta    <= '0;
            cycle_counter_gray_csr_raw <= '0;
        end else begin
            cycle_counter_gray_meta    <= cycle_counter_gray_st;
            cycle_counter_gray_csr_raw <= cycle_counter_gray_meta;
        end
    end
    wire [CLST_TS_W-1:0] cycle_counter_csr = gray2bin_ts(cycle_counter_gray_csr_raw);

    generate
        for (genvar i = 0; i < CLST_NUM_CH; i++) begin : clst_ch_inst
            logic capture_enable_meta, capture_enable_st;
            logic start_toggle_meta, start_toggle_st, start_toggle_st_d;
            logic reset_toggle_meta, reset_toggle_st, reset_toggle_st_d;
            logic overflow_meta, overflow_sync;
            logic [23:0] push_count_meta;
            logic [7:0]  overflow_drop_meta;

            wire start_pulse_st = start_toggle_st ^ start_toggle_st_d;
            wire reset_pulse_st = reset_toggle_st ^ reset_toggle_st_d;
            wire ax_xfer        = ip_valid[i] & cafu_ready[i];
            wire capture_active = capture_enable_st & ~overflow_st[i];

            // ---- Global ingress filter (st_clk domain, shared config) ----
            // Address window compared in cache-line units: a 64 B-aligned byte
            // address has its low 6 bits zero, so dropping them is lossless and
            // avoids a 58-bit add. Window = [start_cl, start_cl + len).
            wire [CLST_FILT_CL_W-1:0] beat_cl  = ip_tdata[i][CLST_FILT_START_W-1:6];
            wire [CLST_FILT_CL_W-1:0] start_cl = filt_start_st[CLST_FILT_START_W-1:6];
            wire [CLST_FILT_CL_W:0]   end_cl   = {1'b0, start_cl} + filt_len_st;
            wire in_window  = ({1'b0, beat_cl} >= {1'b0, start_cl}) &&
                              ({1'b0, beat_cl} <  end_cl);
            wire pass_addr  = ~filt_addr_en_st | in_window;
            // Noise = IP cache uninvolved (orig & final both Invalid==0); this
            // also covers the all-zero null beats (a strict subset).
            wire beat_noise = (ip_tdata[i][55:52] == 4'd0) &&
                              (ip_tdata[i][59:56] == 4'd0);
            wire pass_noise = ~filt_noise_en_st | ~beat_noise;
            wire filter_pass = pass_addr & pass_noise;

            wire push_req       = ax_xfer & capture_active & filter_pass;
            wire push_ok        = push_req & fifo_push_rdy[i];
            wire push_drop      = push_req & ~fifo_push_rdy[i];
            wire pop_ack        = ~beat_valid[i] & fifo_pop_vld[i];

            assign flush_fifo[i]     = eff_ctrl_we[i] & (eff_cmd[i] == CLST_CMD_RESET);
            assign fifo_push_vld[i]  = push_ok;
            assign fifo_pop_rdy[i]   = pop_ack;
            assign overflow_csr[i]   = overflow_sync;

            // Stamp every captured beat with the live shared timer value
            // (st_clk domain, same cycle the IP accepts the beat).
            assign ringbuf_data_in[i] = clst_pack_from_signals(
                ip_tdata[i], ip_tstrb[i], ip_tdest[i], ip_tkeep[i],
                ip_tlast[i], ip_tid[i],   ip_tuser[i], cycle_counter_st
            );

            clst_monitor_async_fifo #(
                .DEPTH   (RING_BUFF_SIZE),
                .DEPTH_W (RING_BUFF_SIZE_W)
            ) cdc_fifo (
                .wr_clk     (st_clk),
                .wr_rst_n   (st_reset_n),
                .rd_clk     (clk),
                .rd_rst_n   (reset_n),
                .aclr       (flush_fifo[i]),
                .push_valid (fifo_push_vld[i]),
                .push_ready (fifo_push_rdy[i]),
                .push_data  (ringbuf_data_in[i]),
                .pop_valid  (fifo_pop_vld[i]),
                .pop_ready  (fifo_pop_rdy[i]),
                .pop_data   (fifo_data_out[i]),
                .empty      (fifo_empty[i]),
                .full       (fifo_full[i]),
                .occupancy  (fifo_occupancy[i])
            );

            // CSR -> CLST clock-domain controls. START clears a prior
            // overflow latch without flushing buffered entries; RESET flushes.
            always_ff @(posedge st_clk or negedge st_reset_n) begin
                if (!st_reset_n) begin
                    capture_enable_meta <= 1'b0;
                    capture_enable_st   <= 1'b0;
                    start_toggle_meta   <= 1'b0;
                    start_toggle_st     <= 1'b0;
                    start_toggle_st_d   <= 1'b0;
                    reset_toggle_meta   <= 1'b0;
                    reset_toggle_st     <= 1'b0;
                    reset_toggle_st_d   <= 1'b0;
                end else begin
                    capture_enable_meta <= capture_enable_csr[i];
                    capture_enable_st   <= capture_enable_meta;
                    start_toggle_meta   <= start_toggle_csr[i];
                    start_toggle_st     <= start_toggle_meta;
                    start_toggle_st_d   <= start_toggle_st;
                    reset_toggle_meta   <= reset_toggle_csr[i];
                    reset_toggle_st     <= reset_toggle_meta;
                    reset_toggle_st_d   <= reset_toggle_st;
                end
            end

            always_ff @(posedge st_clk or negedge st_reset_n) begin
                if (!st_reset_n) begin
                    push_count_st[i]    <= '0;
                    overflow_drop_st[i] <= '0;
                    overflow_st[i]      <= 1'b0;
                end else if (reset_pulse_st) begin
                    push_count_st[i]    <= '0;
                    overflow_drop_st[i] <= '0;
                    overflow_st[i]      <= 1'b0;
                end else begin
                    if (start_pulse_st)
                        overflow_st[i] <= 1'b0;
                    if (push_ok)
                        push_count_st[i] <= push_count_st[i] + 1'b1;
                    if (push_drop) begin
                        overflow_st[i] <= 1'b1;
                        if (overflow_drop_st[i] != 8'hFF)
                            overflow_drop_st[i] <= overflow_drop_st[i] + 1'b1;
                    end
                end
            end

            // Debug/status synchronization from CLST write domain to CSR.
            always_ff @(posedge clk or negedge reset_n) begin
                if (!reset_n) begin
                    overflow_meta      <= 1'b0;
                    overflow_sync      <= 1'b0;
                    push_count_meta    <= '0;
                    push_count_csr[i]  <= '0;
                    overflow_drop_meta <= '0;
                    overflow_drop_csr[i] <= '0;
                end else if (flush_fifo[i]) begin
                    overflow_meta      <= 1'b0;
                    overflow_sync      <= 1'b0;
                    push_count_meta    <= '0;
                    push_count_csr[i]  <= '0;
                    overflow_drop_meta <= '0;
                    overflow_drop_csr[i] <= '0;
                end else begin
                    overflow_meta      <= overflow_st[i];
                    overflow_sync      <= overflow_meta;
                    push_count_meta    <= push_count_st[i];
                    push_count_csr[i]  <= push_count_meta;
                    overflow_drop_meta <= overflow_drop_st[i];
                    overflow_drop_csr[i] <= overflow_drop_meta;
                end
            end

            // CSR-domain control/status and host beat handshake.
            always_ff @(posedge clk) begin
                if (!reset_n) begin
                    state[i]              <= CLST_STATE_IDLE;
                    capture_enable_csr[i] <= 1'b0;
                    start_toggle_csr[i]   <= 1'b0;
                    reset_toggle_csr[i]   <= 1'b0;
                    beat_valid[i]         <= 1'b0;
                    beat_seq[i]           <= '0;
                    latched[i]            <= '0;
                    pop_count[i]          <= '0;
                end else begin
                    if (eff_ctrl_we[i]) begin
                        unique case (eff_cmd[i])
                            CLST_CMD_START: begin
                                state[i]              <= CLST_STATE_RUNNING;
                                capture_enable_csr[i] <= 1'b1;
                                start_toggle_csr[i]   <= ~start_toggle_csr[i];
                            end
                            CLST_CMD_STOP: begin
                                state[i]              <= CLST_STATE_IDLE;
                                capture_enable_csr[i] <= 1'b0;
                            end
                            CLST_CMD_RESET: begin
                                state[i]              <= CLST_STATE_IDLE;
                                capture_enable_csr[i] <= 1'b0;
                                reset_toggle_csr[i]   <= ~reset_toggle_csr[i];
                            end
                            default: ;
                        endcase
                    end else if (capture_enable_csr[i]) begin
                        if (overflow_csr[i])
                            state[i] <= CLST_STATE_OVERFLOW;
                        else if (state[i] == CLST_STATE_OVERFLOW)
                            state[i] <= CLST_STATE_RUNNING;
                    end

                    if (flush_fifo[i]) begin
                        beat_valid[i] <= 1'b0;
                        beat_seq[i]   <= '0;
                        latched[i]    <= '0;
                        pop_count[i]  <= '0;
                    end else begin
                        if (beat_done_we[i]) begin
                            beat_valid[i] <= 1'b0;
                        end else if (pop_ack) begin
                            beat_valid[i] <= 1'b1;
                            latched[i]    <= fifo_data_out[i];
                            beat_seq[i]   <= beat_seq[i] + 1'b1;
                            pop_count[i]  <= pop_count[i] + 1'b1;
                        end
                    end
                end
            end
        end
    endgenerate

    // ========================================================================
    // Read mux (registered, one-cycle latency)
    // ========================================================================
    logic [63:0] status_word     [CLST_NUM_CH];
    logic [63:0] dbg_rb_word     [CLST_NUM_CH];
    logic [63:0] dbg_fsm_word    [CLST_NUM_CH];
    logic [63:0] tdata_lo_word   [CLST_NUM_CH];
    logic [63:0] tdata_hi_word   [CLST_NUM_CH];
    logic [63:0] dbq_data_word   [CLST_NUM_CH];

    generate
        for (genvar i = 0; i < CLST_NUM_CH; i++) begin : clst_ro_mux
            always_comb begin
                status_word[i]                                            = 64'h0;
                status_word[i][2:0]                                       = state[i];
                status_word[i][CLST_STATUS_BEAT_VALID_BIT]                = beat_valid[i];
                status_word[i][CLST_STATUS_SEQ_MSB:CLST_STATUS_SEQ_LSB]   = beat_seq[i];

                dbg_rb_word[i]          = 64'h0;
                dbg_rb_word[i][RING_BUFF_SIZE_W:0] = fifo_occupancy[i];
                dbg_rb_word[i][16]      = fifo_full[i];
                dbg_rb_word[i][17]      = fifo_empty[i];
                dbg_rb_word[i][31:24]   = overflow_drop_csr[i];

                dbg_fsm_word[i]         = 64'h0;
                dbg_fsm_word[i][2:0]    = state[i];
                dbg_fsm_word[i][31:8]   = push_count_csr[i];
                dbg_fsm_word[i][63:32]  = pop_count[i];

                tdata_lo_word[i] = latched[i].tdata_raw[63:0];
                tdata_hi_word[i] = 64'h0;
                tdata_hi_word[i][CLST_TDATA_HI_TDATA_MSB:CLST_TDATA_HI_TDATA_LSB] =
                                    latched[i].tdata_raw[71:64];
                tdata_hi_word[i][CLST_TDATA_HI_TS_MSB:CLST_TDATA_HI_TS_LSB] =
                                    latched[i].timestamp;
                dbq_data_word[i] = {latched[i].dbq_data_1, latched[i].dbq_data_0};
            end
        end
    endgenerate

    // Global read-mux words.
    logic [63:0] global_status_word;
    logic [63:0] global_timer_word;
    logic [63:0] global_filt_ctrl_word;
    logic [63:0] global_filt_start_word;
    logic [63:0] global_filt_len_word;
    always_comb begin
        global_status_word       = 64'h0;
        global_status_word[0]    = global_running_csr;
        global_timer_word        = 64'h0;
        global_timer_word[CLST_TS_W-1:0] = cycle_counter_csr;
        global_filt_ctrl_word    = 64'h0;
        global_filt_ctrl_word[CLST_FILT_CTRL_ADDR_EN_BIT]  = filt_addr_en_csr;
        global_filt_ctrl_word[CLST_FILT_CTRL_NOISE_EN_BIT] = filt_noise_en_csr;
        global_filt_start_word   = 64'h0;
        global_filt_start_word[CLST_FILT_START_W-1:0] = filt_start_csr;
        global_filt_len_word     = 64'h0;
        global_filt_len_word[CLST_FILT_LEN_W-1:0] = filt_len_csr;
    end

    always_ff @(posedge clk) begin
        if (!reset_n) begin
            readdata <= 64'h0;
        end else if (read && in_ch_range) begin
            unique case (off)
                CLST_OFF_STATUS:   readdata <= status_word  [ch_sel];
                CLST_OFF_TDATA_LO: readdata <= tdata_lo_word[ch_sel];
                CLST_OFF_TDATA_HI: readdata <= tdata_hi_word[ch_sel];
                CLST_OFF_DBQ_DATA: readdata <= dbq_data_word[ch_sel];
                CLST_OFF_DBG_RB:   readdata <= dbg_rb_word  [ch_sel];
                CLST_OFF_DBG_FSM:  readdata <= dbg_fsm_word [ch_sel];
                default:           readdata <= 64'h0; // WO regs and gaps
            endcase
        end else if (read && in_global_range) begin
            unique case (global_off)
                CLST_OFF_GLOBAL_STATUS:     readdata <= global_status_word;
                CLST_OFF_GLOBAL_TIMER:      readdata <= global_timer_word;
                CLST_OFF_GLOBAL_FILT_CTRL:  readdata <= global_filt_ctrl_word;
                CLST_OFF_GLOBAL_FILT_START: readdata <= global_filt_start_word;
                CLST_OFF_GLOBAL_FILT_LEN:   readdata <= global_filt_len_word;
                default:                    readdata <= 64'h0; // WO / reserved
            endcase
        end else begin
            readdata <= 64'h0;
        end
    end

    // ========================================================================
    // AVMM bus control (waitrequest / readdatavalid).
    // Kept identical to the original module so the arbiter integration is
    // unchanged: WRITE/READ each take exactly one cycle.
    // ========================================================================
    enum int unsigned { IDLE = 0, WRITE = 2, READ = 4 } avmm_state, avmm_next_state;

    always_comb begin : avmm_next_state_logic
        avmm_next_state = IDLE;
        case (avmm_state)
            IDLE  : avmm_next_state = write ? WRITE : (read ? READ : IDLE);
            WRITE : avmm_next_state = IDLE;
            READ  : avmm_next_state = IDLE;
            default: avmm_next_state = IDLE;
        endcase
    end

    always_comb begin
        case (avmm_state)
            IDLE  : begin waitrequest = 1'b1; readdatavalid = 1'b0; end
            WRITE : begin waitrequest = 1'b0; readdatavalid = 1'b0; end
            READ  : begin waitrequest = 1'b0; readdatavalid = 1'b1; end
            default: begin waitrequest = 1'b1; readdatavalid = 1'b0; end
        endcase
    end

    always_ff @(posedge clk) begin
        if (~reset_n) avmm_state <= IDLE;
        else          avmm_state <= avmm_next_state;
    end

endmodule
