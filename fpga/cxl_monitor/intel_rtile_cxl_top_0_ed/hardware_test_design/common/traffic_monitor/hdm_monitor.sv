/*
* HDM-AXI Access Monitor
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 06/26/2026
*
* Taps the DCOH's physical DRAM accesses on the ip2hdm_aximm0 AXI bus (IP side,
* before mc_top's EMIF-clock CDC) and exposes one ring-buffered event frame to
* the host over AVMM (the 4th avmm_arb slave, 0x300). Part of the unified event
* trace: each beat is stamped with the shared 48-bit timer exported by
* clst_monitor, so the host can merge CLST/HDM/TGEN streams by timestamp alone.
*
* Structure mirrors a single clst_monitor channel: capture in the st_clk
* (= ip2hdm_clk) domain gated by global_running, cross to the CSR clock via a
* clst_monitor_async_fifo parameterized to hdm_evt_t, and serve
* STATUS/DATA_LO/DATA_HI/BEAT_DONE with the same one-cycle same-cycle-rdv AVMM
* handshake the arbiter expects.
*/
`timescale 1ns/1ps
import avmm_arb_pkg::*;
import clst_monitor_pkg::*;   // RING_BUFF_SIZE_W, clst_regs_t (fifo default)
import hdm_monitor_pkg::*;

module hdm_monitor (
    // clocks / resets
    input  logic                 clk,         // CSR/AVMM domain
    input  logic                 reset_n,
    input  logic                 st_clk,      // = ip2hdm_clk (capture domain)
    input  logic                 st_reset_n,

    // shared timebase exports from clst_monitor (st_clk domain)
    input  logic [HDM_TS_W-1:0]  ts_now,
    input  logic                 global_running,
    input  logic                 global_reset_strobe,

    // HDM AXI tap (ip2hdm_aximm0_*, st_clk domain; IP is the master, mc_top
    // drives *ready). Captured on accepted handshakes only.
    input  logic                 arvalid,
    input  logic                 arready,
    input  logic [51:0]          araddr,
    input  logic [7:0]           arid,
    input  logic                 awvalid,
    input  logic                 awready,
    input  logic [51:0]          awaddr,
    input  logic [7:0]           awid,
    input  logic [63:0]          wstrb,
    input  logic                 rvalid,
    input  logic                 rready,
    input  logic                 rlast,
    input  logic [1:0]           rresp,
    input  logic [7:0]           rid,
    input  logic                 bvalid,
    input  logic                 bready,
    input  logic [1:0]           bresp,
    input  logic [7:0]           bid,

    // AVMM slave
    input  logic [63:0]          writedata,
    input  logic                 read,
    input  logic                 write,
    input  logic [7:0]           byteenable,
    output logic [63:0]          readdata,
    output logic                 readdatavalid,
    input  logic [31:0]          address,
    input  logic                 poison,
    output logic                 waitrequest
);

    // Capture R/B responses too (timing of DRAM service / write commit). Set
    // to 0 to halve ring use when only request timing is wanted.
    localparam bit HDM_CAPTURE_RSP = 1'b1;

    localparam int HDM_DEPTH   = HDM_RING_SIZE;
    localparam int HDM_DEPTH_W = $clog2(HDM_RING_SIZE);

    // ====================================================================
    // Optional address-range filter (mirrors clst_monitor's 0x80 filter).
    // Config written in the CSR domain, CDC'd atomically to st_clk via a toggle
    // handshake. AR/AW are windowed on a{r,w}addr[51:6] (HDM device-offset line
    // space); R/B carry no address, so they are gated by an id-match scoreboard
    // against the AR/AW that passed the window. addr_en=0 (default) -> all pass.
    // ====================================================================
    wire [7:0] off     = address[7:0];               // offset within the 0x300 frame
    wire       avmm_we = write & ~poison & byteenable[0];

    // CSR-domain config
    logic                        filt_addr_en_csr;
    logic [HDM_FILT_START_W-1:0] filt_start_csr;
    logic [HDM_FILT_LEN_W-1:0]   filt_len_csr;
    logic                        filt_cfg_toggle_csr;
    always_ff @(posedge clk) begin
        if (!reset_n) begin
            filt_addr_en_csr    <= 1'b0;
            filt_start_csr      <= '0;
            filt_len_csr        <= '0;
            filt_cfg_toggle_csr <= 1'b0;
        end else if (avmm_we) begin
            unique case (off)
                HDM_OFF_FILT_CTRL: begin
                    filt_addr_en_csr    <= writedata[HDM_FILT_CTRL_ADDR_EN_BIT];
                    filt_cfg_toggle_csr <= ~filt_cfg_toggle_csr;
                end
                HDM_OFF_FILT_START: begin
                    filt_start_csr      <= writedata[HDM_FILT_START_W-1:0];
                    filt_cfg_toggle_csr <= ~filt_cfg_toggle_csr;
                end
                HDM_OFF_FILT_LEN: begin
                    filt_len_csr        <= writedata[HDM_FILT_LEN_W-1:0];
                    filt_cfg_toggle_csr <= ~filt_cfg_toggle_csr;
                end
                default: ; // RO / pop / data offsets ignored
            endcase
        end
    end

    // CDC: latch the (long-stable) config words into st_clk on the toggle edge.
    logic                        filt_cfg_meta, filt_cfg_st, filt_cfg_st_d;
    logic                        filt_addr_en_st;
    logic [HDM_FILT_START_W-1:0] filt_start_st;
    logic [HDM_FILT_LEN_W-1:0]   filt_len_st;
    always_ff @(posedge st_clk or negedge st_reset_n) begin
        if (!st_reset_n) begin
            filt_cfg_meta   <= 1'b0;
            filt_cfg_st     <= 1'b0;
            filt_cfg_st_d   <= 1'b0;
            filt_addr_en_st <= 1'b0;
            filt_start_st   <= '0;
            filt_len_st     <= '0;
        end else begin
            filt_cfg_meta <= filt_cfg_toggle_csr;
            filt_cfg_st   <= filt_cfg_meta;
            filt_cfg_st_d <= filt_cfg_st;
            if (filt_cfg_st ^ filt_cfg_st_d) begin
                filt_addr_en_st <= filt_addr_en_csr;
                filt_start_st   <= filt_start_csr;
                filt_len_st     <= filt_len_csr;
            end
        end
    end

    // Window compare in cache-line units (low 6 addr bits dropped, lossless for
    // 64 B-aligned accesses): window = [start_cl, start_cl + len_cl).
    wire [HDM_FILT_CL_W-1:0] ar_cl    = araddr[HDM_FILT_START_W-1:6];
    wire [HDM_FILT_CL_W-1:0] aw_cl    = awaddr[HDM_FILT_START_W-1:6];
    wire [HDM_FILT_CL_W-1:0] start_cl = filt_start_st[HDM_FILT_START_W-1:6];
    wire [HDM_FILT_CL_W:0]   end_cl   = {1'b0, start_cl} + filt_len_st;
    wire ar_in_win = ({1'b0, ar_cl} >= {1'b0, start_cl}) && ({1'b0, ar_cl} < end_cl);
    wire aw_in_win = ({1'b0, aw_cl} >= {1'b0, start_cl}) && ({1'b0, aw_cl} < end_cl);

    // Per-direction id-match scoreboards (indexed by the 8-bit AXI id).
    logic [255:0] rd_passed, wr_passed;
    wire ar_pass = ~filt_addr_en_st | ar_in_win;
    wire aw_pass = ~filt_addr_en_st | aw_in_win;
    wire r_pass  = ~filt_addr_en_st | rd_passed[rid];
    wire b_pass  = ~filt_addr_en_st | wr_passed[bid];

    always_ff @(posedge st_clk or negedge st_reset_n) begin
        if (!st_reset_n) begin
            rd_passed <= '0;
            wr_passed <= '0;
        end else if (global_reset_strobe) begin
            rd_passed <= '0;
            wr_passed <= '0;
        end else begin
            if (global_running && arvalid && arready && ar_pass) rd_passed[arid] <= 1'b1;
            if (global_running && awvalid && awready && aw_pass) wr_passed[awid] <= 1'b1;
            if (rvalid && rready && rlast && rd_passed[rid])      rd_passed[rid] <= 1'b0;
            if (bvalid && bready && wr_passed[bid])               wr_passed[bid] <= 1'b0;
        end
    end

    // ====================================================================
    // Capture (st_clk domain): one accepted beat per cycle, priority
    // AR > AW > R > B. For one outstanding (serial) op these never collide;
    // the dealloc CLFLUSH burst is the only multi-line case (flagged).
    // ====================================================================
    hdm_evt_t cap_evt;
    logic     cap_push;
    always_comb begin
        cap_push          = 1'b0;
        cap_evt           = '0;
        cap_evt.timestamp = ts_now;
        if (global_running) begin
            if (arvalid && arready && ar_pass) begin
                cap_push      = 1'b1;
                cap_evt.phase = HDM_PH_AR;
                cap_evt.addr  = araddr[51:6];
                cap_evt.id    = {4'b0, arid};
            end else if (awvalid && awready && aw_pass) begin
                cap_push         = 1'b1;
                cap_evt.phase    = HDM_PH_AW;
                cap_evt.addr     = awaddr[51:6];
                cap_evt.id       = {4'b0, awid};
                // v1: sample wstrb at AW-accept (single-beat 64 B writes). If the
                // real IP does not present wstrb until W-accept, fold wpartial in
                // on the W beat instead (HW bring-up item).
                cap_evt.wpartial = (wstrb != {64{1'b1}});
            end else if (HDM_CAPTURE_RSP && rvalid && rready && rlast && r_pass) begin
                cap_push      = 1'b1;
                cap_evt.phase = HDM_PH_R;
                cap_evt.id    = {4'b0, rid};
                cap_evt.resp  = rresp;
            end else if (HDM_CAPTURE_RSP && bvalid && bready && b_pass) begin
                cap_push      = 1'b1;
                cap_evt.phase = HDM_PH_B;
                cap_evt.id    = {4'b0, bid};
                cap_evt.resp  = bresp;
            end
        end
    end

    // ====================================================================
    // CDC ring: st_clk write -> CSR read. Cleared on global_reset_strobe
    // (fires whenever the shared timeline re-zeroes, RESET or START).
    // ====================================================================
    logic                     fifo_push_rdy;
    logic                     fifo_pop_vld;
    logic                     fifo_pop_rdy;
    logic                     fifo_empty;
    logic                     fifo_full;
    logic [HDM_DEPTH_W:0]      fifo_occ;
    hdm_evt_t                  fifo_dout;

    clst_monitor_async_fifo #(
        .T       (hdm_evt_t),
        .DEPTH   (HDM_DEPTH),
        .DEPTH_W (HDM_DEPTH_W)
    ) u_fifo (
        .wr_clk     (st_clk),
        .wr_rst_n   (st_reset_n),
        .rd_clk     (clk),
        .rd_rst_n   (reset_n),
        .aclr       (global_reset_strobe),
        .push_valid (cap_push & fifo_push_rdy),   // drop on full (overflow)
        .push_ready (fifo_push_rdy),
        .push_data  (cap_evt),
        .pop_valid  (fifo_pop_vld),
        .pop_ready  (fifo_pop_rdy),
        .pop_data   (fifo_dout),
        .empty      (fifo_empty),
        .full       (fifo_full),
        .occupancy  (fifo_occ)
    );

    // ====================================================================
    // global_reset_strobe (st_clk pulse) -> CSR-domain pulse, so the readout
    // state (beat_valid/latched/seq) clears in step with the ring. Without
    // this a stale beat from a prior run could surface after a reset.
    // ====================================================================
    logic rst_toggle_st;
    always_ff @(posedge st_clk or negedge st_reset_n) begin
        if (!st_reset_n)              rst_toggle_st <= 1'b0;
        else if (global_reset_strobe) rst_toggle_st <= ~rst_toggle_st;
    end
    logic rst_tog_meta, rst_tog_csr, rst_tog_csr_d;
    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            rst_tog_meta  <= 1'b0;
            rst_tog_csr   <= 1'b0;
            rst_tog_csr_d <= 1'b0;
        end else begin
            rst_tog_meta  <= rst_toggle_st;
            rst_tog_csr   <= rst_tog_meta;
            rst_tog_csr_d <= rst_tog_csr;
        end
    end
    wire rst_pulse_csr = rst_tog_csr ^ rst_tog_csr_d;

    // ====================================================================
    // Readout (CSR domain): pop one beat into `latched`, raise beat_valid,
    // bump seq; host pops via BEAT_DONE. Mirrors one clst_monitor channel.
    // ====================================================================
    wire beat_done_we = avmm_we & (off == HDM_OFF_BEAT_DONE) & writedata[0];

    logic        beat_valid;
    logic [31:0] beat_seq;
    hdm_evt_t    latched;

    wire pop_ack = ~beat_valid & fifo_pop_vld;
    assign fifo_pop_rdy = pop_ack;

    always_ff @(posedge clk) begin
        if (!reset_n) begin
            beat_valid <= 1'b0;
            beat_seq   <= '0;
            latched    <= '0;
        end else if (rst_pulse_csr) begin
            beat_valid <= 1'b0;
            beat_seq   <= '0;
            latched    <= '0;
        end else begin
            if (beat_done_we) begin
                beat_valid <= 1'b0;
            end else if (pop_ack) begin
                beat_valid <= 1'b1;
                latched    <= fifo_dout;
                beat_seq   <= beat_seq + 1'b1;
            end
        end
    end

    // ---- Read mux words ----
    logic [63:0] status_word, data_lo_word, data_hi_word;
    always_comb begin
        status_word        = 64'h0;
        status_word[8]     = beat_valid;
        status_word[63:32] = beat_seq;
        data_lo_word       = hdm_data_lo(latched);
        data_hi_word       = hdm_data_hi(latched);
    end

    always_ff @(posedge clk) begin
        if (!reset_n) begin
            readdata <= 64'h0;
        end else if (read) begin
            unique case (off)
                HDM_OFF_STATUS:     readdata <= status_word;
                HDM_OFF_DATA_LO:    readdata <= data_lo_word;
                HDM_OFF_DATA_HI:    readdata <= data_hi_word;
                HDM_OFF_FILT_CTRL:  readdata <= {63'h0, filt_addr_en_csr};
                HDM_OFF_FILT_START: readdata <= {{(64-HDM_FILT_START_W){1'b0}}, filt_start_csr};
                HDM_OFF_FILT_LEN:   readdata <= {{(64-HDM_FILT_LEN_W){1'b0}}, filt_len_csr};
                default:            readdata <= 64'h0;  // WO / reserved
            endcase
        end else begin
            readdata <= 64'h0;
        end
    end

    // ====================================================================
    // AVMM bus control (waitrequest / readdatavalid) — identical to
    // clst_monitor so avmm_arb's same_cycle_rdv path works unchanged.
    // ====================================================================
    enum int unsigned { IDLE = 0, WRITE = 2, READ = 4 } avmm_state, avmm_next_state;

    always_comb begin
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
