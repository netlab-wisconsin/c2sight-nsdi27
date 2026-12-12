/*
* Traffic Generator — Top-level Wrapper
* Author: Peichen Guo
* Email: pguo36@wisc.edu
*
* The traffic generator straddles two clock domains:
*   - AVMM/CSR domain (clk, reset_n) — ip2csr_avmm_clk, ~125 MHz
*   - AXI/PLD  domain (axi_clk, axi_reset_n) — ip2hdm_clk, 400 MHz
*
* This wrapper instantiates the two halves of the traffic generator
* (traffic_generator_csr and traffic_generator_axi) along with two dcfifo
* instances that carry tgen_cmd_t (CSR→AXI) and tgen_rsp_t (AXI→CSR)
* packets across the clock boundary. Single-bit live status (axi_engine_idle
* and the AXI valid/ready debug bits) is passed through intel_std_synchronizer
* instances.
*
* The motivation is described in TODO.md: the previous monolithic module
* sampled the CXL IP AXI signals in the AVMM clock, which violated AXI
* synchronous protocol assumptions and produced intermittent task hangs
* (req_counter=1, resp_counter=0, no live valid/ready visible).
*
* The host-facing AVMM register layout and access semantics are unchanged.
*/
`timescale 1ns/1ps
import traffic_generator_pkg::*;

module traffic_generator (
    // ========================================================================
    // AVMM/CSR clock domain
    // ========================================================================
    input  logic        clk,           // ip2csr_avmm_clk
    input  logic        reset_n,       // ip2csr_avmm_rstn

    // ========================================================================
    // AXI/PLD clock domain
    // ========================================================================
    input  logic        axi_clk,       // ip2hdm_clk
    input  logic        axi_reset_n,   // ip2hdm_reset_n

    // ========================================================================
    // Shared timebase (from clst_monitor via traffic_monitor) for the TGEN
    // self-report trace ring. axi_clk domain (= clst_monitor st_clk).
    // ========================================================================
    input  logic [TGEN_TRACE_TS_W-1:0] ts_now,
    input  logic                       global_running,
    input  logic                       global_reset_strobe,

    // ========================================================================
    // AVMM Slave Interface (Configuration from Host)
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
    // AXI Manager Interface (to CXL IP)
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
    // Second AXI Manager Interface (cafu2ip_aximm0), stolen from the vendor
    // example AFU. Pure pass-through, same clock domain as axi1_* — no CDC.
    // Active only in dual-port mode; inert with the mode bit clear.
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
    output logic         axi0_rready
);

    // ========================================================================
    // Internal CDC wires
    // ========================================================================
    // CSR → AXI command path. The dcfifo is 384 b × 4 deep; we pack tgen_cmd_t
    // into the low TGEN_CMD_WIDTH bits and zero-fill the upper bits.
    tgen_cmd_t cmd_data_csr;
    logic      cmd_wrreq;
    logic      cmd_wrfull;

    tgen_cmd_t cmd_data_axi;
    logic      cmd_rdreq;
    logic      cmd_rdempty;

    // AXI → CSR response path.
    tgen_rsp_t rsp_data_axi;
    logic      rsp_wrreq;
    logic      rsp_wrfull;

    tgen_rsp_t rsp_data_csr;
    logic      rsp_rdreq;
    logic      rsp_rdempty;

    // Single-bit live signals from AXI to CSR domain.
    logic      axi_engine_idle_axi;
    logic      axi_engine_idle_sync;

    logic      axi1_awvalid_sync, axi1_awready_sync;
    logic      axi1_wvalid_sync,  axi1_wready_sync;
    logic      axi1_bvalid_sync,  axi1_bready_sync;
    logic      axi1_arvalid_sync, axi1_arready_sync;
    logic      axi1_rvalid_sync,  axi1_rready_sync;

    // TGEN self-report trace ring wires (AXI capture -> async fifo -> CSR read).
    tgen_evt_t trace_evt_axi;
    logic      trace_push_axi;
    tgen_evt_t trace_pop_data;
    logic      trace_pop_vld, trace_pop_rdy;
    logic      trace_rst_toggle;

    // batch-stats CDC: two CSR->AXI toggles, eight AXI->CSR gray-coded seq
    // bits. sel/val cross unsynchronized — quasi-static by protocol, bounded
    // by a set_max_delay (see constraints/cxltyp2_ed.sdc).
    logic        bstat_clear_toggle_csr, bstat_shutter_toggle_csr;
    logic        bstat_clear_toggle_sync, bstat_shutter_toggle_sync;
    logic [5:0]  bstat_sel_w;
    logic [63:0] bstat_val_w;
    logic [7:0]  bstat_seq_gray_axi, bstat_seq_gray_sync;

    // walker CDC: one quasi-static bank per port CSR->AXI (SDC-bounded, like
    // bstat sel/val), one STEP toggle per port through a 3-FF synchronizer,
    // and the engines' readback coming back quasi-static.
    tgen_walk_bank_t [1:0] walk_bank_w;
    tgen_walk_rb_t   [1:0] walk_rb_w;
    // Partial-write strobe bank / witness. Quasi-static both ways, so neither
    // needs a synchronizer — and neither may be read while its port is running
    // (ds 2026-09-10 §3.1, same rule as the walker readback).
    tgen_pw_bank_t   [1:0] pw_bank_w;
    tgen_pw_rb_t     [1:0] pw_rb_w;
    logic            [1:0] walk_step_toggle_csr;
    logic            [1:0] walk_step_toggle_sync;

    // ========================================================================
    // Shared FIFO async clear — either domain's reset flushes both FIFOs.
    // GUI_dc_aclr=true with the per-domain aclr_synch=true bits handles the
    // metastable-safe internal synchronization for us.
    // ========================================================================
    wire fifo_aclr = !reset_n || !axi_reset_n;

    // ========================================================================
    // CSR domain instance
    // ========================================================================
    // ---- global outstanding window, CSR <-> AXI ---------------------------
    // Two QUASI-STATIC buses, deliberately not synchronised bit by bit. N is
    // only written while the generator is drained and is sampled in the AXI
    // domain on the launch pulse; the status word is only read while it is
    // stopped. Both are documented as such at their register definitions --
    // the shuttered BSTAT bank is what a figure quotes.
    logic [15:0] cfg_window_n_w;
    logic [63:0] window_status_w;

    traffic_generator_csr u_csr (
        .clk                   (clk),
        .reset_n               (reset_n),

        .address               (address),
        .read                  (read),
        .write                 (write),
        .writedata             (writedata),
        .byteenable            (byteenable),
        .readdata              (readdata),
        .readdatavalid         (readdatavalid),
        .waitrequest           (waitrequest),
        .poison                (poison),

        .cmd_data              (cmd_data_csr),
        .cmd_wrfull            (cmd_wrfull),
        .cmd_wrreq             (cmd_wrreq),

        .rsp_data              (rsp_data_csr),
        .rsp_rdempty           (rsp_rdempty),
        .rsp_rdreq             (rsp_rdreq),

        .axi_engine_idle_sync  (axi_engine_idle_sync),

        .axi1_awvalid_sync     (axi1_awvalid_sync),
        .axi1_awready_sync     (axi1_awready_sync),
        .axi1_wvalid_sync      (axi1_wvalid_sync),
        .axi1_wready_sync      (axi1_wready_sync),
        .axi1_bvalid_sync      (axi1_bvalid_sync),
        .axi1_bready_sync      (axi1_bready_sync),
        .axi1_arvalid_sync     (axi1_arvalid_sync),
        .axi1_arready_sync     (axi1_arready_sync),
        .axi1_rvalid_sync      (axi1_rvalid_sync),
        .axi1_rready_sync      (axi1_rready_sync),

        .trace_pop_data        (trace_pop_data),
        .trace_pop_vld         (trace_pop_vld),
        .trace_pop_rdy         (trace_pop_rdy),
        .trace_rst_toggle      (trace_rst_toggle),

        .bstat_sel             (bstat_sel_w),
        .bstat_clear_toggle    (bstat_clear_toggle_csr),
        .bstat_shutter_toggle  (bstat_shutter_toggle_csr),
        .bstat_seq_gray_sync   (bstat_seq_gray_sync),
        .bstat_val             (bstat_val_w),

        .walk_bank             (walk_bank_w),
        .walk_step_toggle      (walk_step_toggle_csr),
        .walk_rb               (walk_rb_w),
        .pw_bank               (pw_bank_w),
        .pw_rb                 (pw_rb_w),

        .cfg_window_n_o        (cfg_window_n_w),
        .window_status         (window_status_w)
    );

    // ========================================================================
    // AXI domain instance
    // ========================================================================
    traffic_generator_axi u_axi (
        .axi_clk               (axi_clk),
        .axi_reset_n           (axi_reset_n),

        .cmd_data              (cmd_data_axi),
        .cmd_rdempty           (cmd_rdempty),
        .cmd_rdreq             (cmd_rdreq),

        .rsp_data              (rsp_data_axi),
        .rsp_wrfull            (rsp_wrfull),
        .rsp_wrreq             (rsp_wrreq),

        .axi_engine_idle       (axi_engine_idle_axi),

        .axi1_awid             (axi1_awid),
        .axi1_awaddr           (axi1_awaddr),
        .axi1_awlen            (axi1_awlen),
        .axi1_awsize           (axi1_awsize),
        .axi1_awburst          (axi1_awburst),
        .axi1_awlock           (axi1_awlock),
        .axi1_awcache          (axi1_awcache),
        .axi1_awprot           (axi1_awprot),
        .axi1_awqos            (axi1_awqos),
        .axi1_awregion         (axi1_awregion),
        .axi1_awuser           (axi1_awuser),
        .axi1_awatop           (axi1_awatop),
        .axi1_awvalid          (axi1_awvalid),
        .axi1_awready          (axi1_awready),

        .axi1_wdata            (axi1_wdata),
        .axi1_wstrb            (axi1_wstrb),
        .axi1_wlast            (axi1_wlast),
        .axi1_wuser            (axi1_wuser),
        .axi1_wvalid           (axi1_wvalid),
        .axi1_wready           (axi1_wready),

        .axi1_bid              (axi1_bid),
        .axi1_bresp            (axi1_bresp),
        .axi1_buser            (axi1_buser),
        .axi1_bvalid           (axi1_bvalid),
        .axi1_bready           (axi1_bready),

        .axi1_arid             (axi1_arid),
        .axi1_araddr           (axi1_araddr),
        .axi1_arlen            (axi1_arlen),
        .axi1_arsize           (axi1_arsize),
        .axi1_arburst          (axi1_arburst),
        .axi1_arlock           (axi1_arlock),
        .axi1_arcache          (axi1_arcache),
        .axi1_arprot           (axi1_arprot),
        .axi1_arqos            (axi1_arqos),
        .axi1_arregion         (axi1_arregion),
        .axi1_aruser           (axi1_aruser),
        .axi1_arvalid          (axi1_arvalid),
        .axi1_arready          (axi1_arready),

        .axi1_rid              (axi1_rid),
        .axi1_rdata            (axi1_rdata),
        .axi1_rresp            (axi1_rresp),
        .axi1_rlast            (axi1_rlast),
        .axi1_ruser            (axi1_ruser),
        .axi1_rvalid           (axi1_rvalid),
        .axi1_rready           (axi1_rready),

        .ts_now                (ts_now),
        .global_running        (global_running),
        .trace_evt             (trace_evt_axi),
        .trace_push            (trace_push_axi),

        .global_reset_strobe      (global_reset_strobe),
        .bstat_clear_toggle_sync  (bstat_clear_toggle_sync),
        .bstat_shutter_toggle_sync(bstat_shutter_toggle_sync),
        .bstat_sel                (bstat_sel_w),
        .bstat_val                (bstat_val_w),
        .bstat_seq_gray           (bstat_seq_gray_axi),

        .walk_bank                (walk_bank_w),
        .walk_step_toggle_sync    (walk_step_toggle_sync),
        .walk_rb                  (walk_rb_w),
        .pw_bank                  (pw_bank_w),
        .pw_rb                    (pw_rb_w),

        .cfg_window_n             (cfg_window_n_w),
        .window_status            (window_status_w),

        .axi0_awid             (axi0_awid),
        .axi0_awaddr           (axi0_awaddr),
        .axi0_awlen            (axi0_awlen),
        .axi0_awsize           (axi0_awsize),
        .axi0_awburst          (axi0_awburst),
        .axi0_awlock           (axi0_awlock),
        .axi0_awcache          (axi0_awcache),
        .axi0_awprot           (axi0_awprot),
        .axi0_awqos            (axi0_awqos),
        .axi0_awregion         (axi0_awregion),
        .axi0_awuser           (axi0_awuser),
        .axi0_awatop           (axi0_awatop),
        .axi0_awvalid          (axi0_awvalid),
        .axi0_awready          (axi0_awready),

        .axi0_wdata            (axi0_wdata),
        .axi0_wstrb            (axi0_wstrb),
        .axi0_wlast            (axi0_wlast),
        .axi0_wuser            (axi0_wuser),
        .axi0_wvalid           (axi0_wvalid),
        .axi0_wready           (axi0_wready),

        .axi0_bid              (axi0_bid),
        .axi0_bresp            (axi0_bresp),
        .axi0_buser            (axi0_buser),
        .axi0_bvalid           (axi0_bvalid),
        .axi0_bready           (axi0_bready),

        .axi0_arid             (axi0_arid),
        .axi0_araddr           (axi0_araddr),
        .axi0_arlen            (axi0_arlen),
        .axi0_arsize           (axi0_arsize),
        .axi0_arburst          (axi0_arburst),
        .axi0_arlock           (axi0_arlock),
        .axi0_arcache          (axi0_arcache),
        .axi0_arprot           (axi0_arprot),
        .axi0_arqos            (axi0_arqos),
        .axi0_arregion         (axi0_arregion),
        .axi0_aruser           (axi0_aruser),
        .axi0_arvalid          (axi0_arvalid),
        .axi0_arready          (axi0_arready),

        .axi0_rid              (axi0_rid),
        .axi0_rdata            (axi0_rdata),
        .axi0_rresp            (axi0_rresp),
        .axi0_rlast            (axi0_rlast),
        .axi0_ruser            (axi0_ruser),
        .axi0_rvalid           (axi0_rvalid),
        .axi0_rready           (axi0_rready)
    );

    // ========================================================================
    // TGEN self-report trace ring (AXI -> CSR). Reuses the generalized async
    // fifo (T = tgen_evt_t); aclr'd whenever the shared timeline re-zeroes.
    // ========================================================================
    // global_reset_strobe (axi_clk pulse) -> toggle for the CSR-side readout reset.
    always_ff @(posedge axi_clk or negedge axi_reset_n) begin
        if (!axi_reset_n)             trace_rst_toggle <= 1'b0;
        else if (global_reset_strobe) trace_rst_toggle <= ~trace_rst_toggle;
    end

    clst_monitor_async_fifo #(
        .T       (tgen_evt_t),
        .DEPTH   (TGEN_TRACE_RING),
        .DEPTH_W ($clog2(TGEN_TRACE_RING))
    ) u_trace_fifo (
        .wr_clk     (axi_clk),
        .wr_rst_n   (axi_reset_n),
        .rd_clk     (clk),
        .rd_rst_n   (reset_n),
        .aclr       (fifo_aclr | global_reset_strobe),
        .push_valid (trace_push_axi),
        .push_ready (/* drop on full */),
        .push_data  (trace_evt_axi),
        .pop_valid  (trace_pop_vld),
        .pop_ready  (trace_pop_rdy),
        .pop_data   (trace_pop_data),
        .empty      (),
        .full       (),
        .occupancy  ()
    );

    // ========================================================================
    // CSR → AXI command FIFO. 384 b × 4 deep. wrclk = CSR (clk), rdclk = AXI.
    // ========================================================================
    // ELABORATION-TIME WIDTH GUARD. dcfifo4x384 is a generated, fixed-width IP:
    // if a field is added to tgen_cfg_t / tgen_port_rsp_t and the packet
    // outgrows 384 bits, the zero-fill replications below take a NEGATIVE count
    // and the failure surfaces as an obscure width message far from the cause.
    // Fail here instead, naming the packet and both numbers. (Checked at
    // elaboration, not in an initial block, so synthesis sees it too.)
    if (TGEN_CMD_WIDTH > TGEN_FIFO_WIDTH)
        $fatal(1, "tgen_cmd_t is %0d bits, exceeds TGEN_FIFO_WIDTH %0d",
               TGEN_CMD_WIDTH, TGEN_FIFO_WIDTH);
    if (TGEN_RSP_WIDTH > TGEN_FIFO_WIDTH)
        $fatal(1, "tgen_rsp_t is %0d bits, exceeds TGEN_FIFO_WIDTH %0d",
               TGEN_RSP_WIDTH, TGEN_FIFO_WIDTH);

    wire [TGEN_FIFO_WIDTH-1:0] cmd_fifo_wrdata;
    wire [TGEN_FIFO_WIDTH-1:0] cmd_fifo_rdata;

    assign cmd_fifo_wrdata = {{(TGEN_FIFO_WIDTH-TGEN_CMD_WIDTH){1'b0}}, cmd_data_csr};
    assign cmd_data_axi    = cmd_fifo_rdata[TGEN_CMD_WIDTH-1:0];

    dcfifo4x384 u_cmd_fifo (
        .data    (cmd_fifo_wrdata),
        .wrreq   (cmd_wrreq),
        .wrclk   (clk),
        .wrfull  (cmd_wrfull),
        .rdreq   (cmd_rdreq),
        .rdclk   (axi_clk),
        .q       (cmd_fifo_rdata),
        .rdempty (cmd_rdempty),
        .aclr    (fifo_aclr)
    );

    // ========================================================================
    // AXI → CSR response FIFO. 384 b × 4 deep. wrclk = AXI, rdclk = CSR (clk).
    // ========================================================================
    wire [TGEN_FIFO_WIDTH-1:0] rsp_fifo_wrdata;
    wire [TGEN_FIFO_WIDTH-1:0] rsp_fifo_rdata;

    assign rsp_fifo_wrdata = {{(TGEN_FIFO_WIDTH-TGEN_RSP_WIDTH){1'b0}}, rsp_data_axi};
    assign rsp_data_csr    = rsp_fifo_rdata[TGEN_RSP_WIDTH-1:0];

    dcfifo4x384 u_rsp_fifo (
        .data    (rsp_fifo_wrdata),
        .wrreq   (rsp_wrreq),
        .wrclk   (axi_clk),
        .wrfull  (rsp_wrfull),
        .rdreq   (rsp_rdreq),
        .rdclk   (clk),
        .q       (rsp_fifo_rdata),
        .rdempty (rsp_rdempty),
        .aclr    (fifo_aclr)
    );

    // ========================================================================
    // Single-bit CDC synchronizers (intel_std_synchronizer_nocut, default
    // depth=3). The AXI→CSR direction needs synced bits for:
    //   - axi_engine_idle  (used in DEVICE_READY)
    //   - 10 AXI valid/ready bits (used in TGEN_DBG_AXI_CHAN, debug only)
    //
    // Each bit is synchronized independently — multi-bit consistency is NOT
    // guaranteed across these wires. The cmd/rsp FIFOs are the channel for
    // anything that needs atomic multi-bit transfer.
    //
    // Quartus needs an SDC false-path or set_max_skew between the source FF
    // and the synchronizer input; the per-instance altera attributes inside
    // intel_std_synchronizer_nocut tag these registers for automatic MTBF
    // analysis but the path itself still needs an SDC constraint. The
    // existing project SDC handling for the cxl_pio synchronizers is
    // expected to cover this since the same module is reused.
    // ========================================================================
    intel_std_synchronizer_nocut u_sync_engine_idle (
        .clk (clk), .reset_n (reset_n),
        .din (axi_engine_idle_axi), .dout (axi_engine_idle_sync)
    );

    intel_std_synchronizer_nocut u_sync_awvalid (
        .clk (clk), .reset_n (reset_n),
        .din (axi1_awvalid), .dout (axi1_awvalid_sync));
    intel_std_synchronizer_nocut u_sync_awready (
        .clk (clk), .reset_n (reset_n),
        .din (axi1_awready), .dout (axi1_awready_sync));
    intel_std_synchronizer_nocut u_sync_wvalid (
        .clk (clk), .reset_n (reset_n),
        .din (axi1_wvalid), .dout (axi1_wvalid_sync));
    intel_std_synchronizer_nocut u_sync_wready (
        .clk (clk), .reset_n (reset_n),
        .din (axi1_wready), .dout (axi1_wready_sync));
    intel_std_synchronizer_nocut u_sync_bvalid (
        .clk (clk), .reset_n (reset_n),
        .din (axi1_bvalid), .dout (axi1_bvalid_sync));
    intel_std_synchronizer_nocut u_sync_bready (
        .clk (clk), .reset_n (reset_n),
        .din (axi1_bready), .dout (axi1_bready_sync));
    intel_std_synchronizer_nocut u_sync_arvalid (
        .clk (clk), .reset_n (reset_n),
        .din (axi1_arvalid), .dout (axi1_arvalid_sync));
    intel_std_synchronizer_nocut u_sync_arready (
        .clk (clk), .reset_n (reset_n),
        .din (axi1_arready), .dout (axi1_arready_sync));
    intel_std_synchronizer_nocut u_sync_rvalid (
        .clk (clk), .reset_n (reset_n),
        .din (axi1_rvalid), .dout (axi1_rvalid_sync));
    intel_std_synchronizer_nocut u_sync_rready (
        .clk (clk), .reset_n (reset_n),
        .din (axi1_rready), .dout (axi1_rready_sync));

    // ---- batch-stats CDC ---------------------------------------------------
    // CSR -> AXI: two level toggles, edge-detected on the far side.
    // AXI -> CSR: the 8-bit snapshot sequence, GRAY coded so a mid-flight
    // sample can only ever be off by the one bit that is changing.
    intel_std_synchronizer_nocut u_sync_bstat_clr (
        .clk (axi_clk), .reset_n (axi_reset_n),
        .din (bstat_clear_toggle_csr), .dout (bstat_clear_toggle_sync));
    intel_std_synchronizer_nocut u_sync_bstat_sht (
        .clk (axi_clk), .reset_n (axi_reset_n),
        .din (bstat_shutter_toggle_csr), .dout (bstat_shutter_toggle_sync));
    // ---- walker STEP CDC ---------------------------------------------------
    // One toggle per port, CSR -> AXI, edge-detected inside traffic_generator_axi.
    // BASE/BASIS and the readback registers cross UNSYNCHRONIZED and are
    // quasi-static by protocol, bounded by set_max_delay in
    // constraints/cxltyp2_ed.sdc — same argument as bstat sel/val.
    intel_std_synchronizer_nocut u_sync_walk_step1 (
        .clk (axi_clk), .reset_n (axi_reset_n),
        .din (walk_step_toggle_csr[1]), .dout (walk_step_toggle_sync[1]));
    intel_std_synchronizer_nocut u_sync_walk_step0 (
        .clk (axi_clk), .reset_n (axi_reset_n),
        .din (walk_step_toggle_csr[0]), .dout (walk_step_toggle_sync[0]));

    genvar gi;
    generate
        for (gi = 0; gi < 8; gi++) begin : g_sync_bstat_seq
            intel_std_synchronizer_nocut u_sync_seq (
                .clk (clk), .reset_n (reset_n),
                .din (bstat_seq_gray_axi[gi]), .dout (bstat_seq_gray_sync[gi]));
        end
    endgenerate

`ifndef SYNTHESIS
    initial begin
        $display("========================================");
        $display(" Traffic Generator (CDC) Initialized");
        $display("   CSR domain: clk = ip2csr_avmm_clk");
        $display("   AXI domain: clk = ip2hdm_clk");
        $display("   cmd fifo width = %0d (packed in %0d)", TGEN_CMD_WIDTH, TGEN_FIFO_WIDTH);
        $display("   rsp fifo width = %0d (packed in %0d)", TGEN_RSP_WIDTH, TGEN_FIFO_WIDTH);
        $display("========================================");
    end
`endif

endmodule : traffic_generator
