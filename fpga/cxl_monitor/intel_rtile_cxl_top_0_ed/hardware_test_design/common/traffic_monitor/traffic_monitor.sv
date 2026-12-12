/*
* Traffic Monitor Top Module
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 02/06/2026
* Description: Top-level module integrating AVMM arbiter, test register, 
*              and CLST monitor with address-based routing
*/
`timescale 1ns/1ps
import traffic_monitor_pkg::*;
import avmm_arb_pkg::*;
import avmm_test_reg_pkg::*;
import traffic_generator_pkg::*;
import clst_monitor_pkg::*;

module traffic_monitor (
    // ========================================================================
    // Clock and Reset
    // ========================================================================
    // Primary AVMM/CSR clock (ip2csr_avmm_clk).
    input  logic                        clk,
    input  logic                        reset_n,
    // AXI/PLD clock (ip2hdm_clk) used by the traffic_generator AXI half. The
    // CXL IP CAFU AXI-MM interface (axi1_*) lives in this domain; the
    // traffic_generator wrapper instantiates dcfifo CDC primitives between
    // the two domains.
    input  logic                        axi_clk,
    input  logic                        axi_reset_n,


    // ========================================================================
    // AXI-ST Interfaces (pass-through to CLST Monitor)
    // ========================================================================
    // Slice 0 Device
    input  logic                        ip2cafu_axistd0_tvalid,
    input  logic  [71:0]                ip2cafu_axistd0_tdata,
    input  logic  [8:0]                 ip2cafu_axistd0_tstrb,
    input  logic  [2:0]                 ip2cafu_axistd0_tdest,
    input  logic  [8:0]                 ip2cafu_axistd0_tkeep,
    input  logic                        ip2cafu_axistd0_tlast,
    input  logic  [7:0]                 ip2cafu_axistd0_tid,
    input  logic  [7:0]                 ip2cafu_axistd0_tuser,
    input  logic                        cafu2ip_axistd0_tready,
    
    // Slice 0 Host
    input  logic                        ip2cafu_axisth0_tvalid,
    input  logic  [71:0]                ip2cafu_axisth0_tdata,
    input  logic  [8:0]                 ip2cafu_axisth0_tstrb,
    input  logic  [2:0]                 ip2cafu_axisth0_tdest,
    input  logic  [8:0]                 ip2cafu_axisth0_tkeep,
    input  logic                        ip2cafu_axisth0_tlast,
    input  logic  [7:0]                 ip2cafu_axisth0_tid,
    input  logic  [7:0]                 ip2cafu_axisth0_tuser,
    input  logic                        cafu2ip_axisth0_tready,
    
    // Slice 1 Device
    input  logic                        ip2cafu_axistd1_tvalid,
    input  logic  [71:0]                ip2cafu_axistd1_tdata,
    input  logic  [8:0]                 ip2cafu_axistd1_tstrb,
    input  logic  [2:0]                 ip2cafu_axistd1_tdest,
    input  logic  [8:0]                 ip2cafu_axistd1_tkeep,
    input  logic                        ip2cafu_axistd1_tlast,
    input  logic  [7:0]                 ip2cafu_axistd1_tid,
    input  logic  [7:0]                 ip2cafu_axistd1_tuser,
    input  logic                        cafu2ip_axistd1_tready,
    
    // Slice 1 Host
    input  logic                        ip2cafu_axisth1_tvalid,
    input  logic  [71:0]                ip2cafu_axisth1_tdata,
    input  logic  [8:0]                 ip2cafu_axisth1_tstrb,
    input  logic  [2:0]                 ip2cafu_axisth1_tdest,
    input  logic  [8:0]                 ip2cafu_axisth1_tkeep,
    input  logic                        ip2cafu_axisth1_tlast,
    input  logic  [7:0]                 ip2cafu_axisth1_tid,
    input  logic  [7:0]                 ip2cafu_axisth1_tuser,
    input  logic                        cafu2ip_axisth1_tready,
    
    // ========================================================================
    // AVMM Slave Interface (from Host)
    // ========================================================================
    input  logic [31:0]                 address,
    input  logic                        read,
    input  logic                        write,
    input  logic [63:0]                 writedata,
    input  logic [7:0]                  byteenable,
    output logic [63:0]                 readdata,
    output logic                        readdatavalid,
    output logic                        waitrequest,
    input  logic                        poison,
    
    // ========================================================================
    // AXI Manager Interface (from Traffic Generator to CXL IP)
    // ========================================================================
    // AW (Write Address Channel)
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
    
    // W (Write Data Channel)
    output logic [511:0] axi1_wdata,
    output logic [63:0]  axi1_wstrb,
    output logic         axi1_wlast,
    output logic         axi1_wuser,
    output logic         axi1_wvalid,
    input  logic         axi1_wready,
    
    // B (Write Response Channel)
    input  logic [11:0]  axi1_bid,
    input  logic [1:0]   axi1_bresp,
    input  logic [3:0]   axi1_buser,
    input  logic         axi1_bvalid,
    output logic         axi1_bready,
    
    // AR (Read Address Channel)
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
    
    // R (Read Data Channel)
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
    
    // W (Write Data Channel)
    output logic [511:0] axi0_wdata,
    output logic [63:0]  axi0_wstrb,
    output logic         axi0_wlast,
    output logic         axi0_wuser,
    output logic         axi0_wvalid,
    input  logic         axi0_wready,
    
    // B (Write Response Channel)
    input  logic [11:0]  axi0_bid,
    input  logic [1:0]   axi0_bresp,
    input  logic [3:0]   axi0_buser,
    input  logic         axi0_bvalid,
    output logic         axi0_bready,
    
    // AR (Read Address Channel)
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
    
    // R (Read Data Channel)
    input  logic [11:0]  axi0_rid,
    input  logic [511:0] axi0_rdata,
    input  logic [1:0]   axi0_rresp,
    input  logic         axi0_rlast,
    input  logic         axi0_ruser,
    input  logic         axi0_rvalid,
    output logic         axi0_rready,

    // ========================================================================
    // HDM AXI tap (ip2hdm_clk = axi_clk domain). Inputs only — passively
    // observed by hdm_monitor. The bus is split by direction: the request side
    // is ip2hdm_aximm0_* (IP -> mc_top), the response/ready side is
    // hdm2ip_aximm0_* (mc_top -> IP). Wired in ed_top_wrapper_typ2.sv (F9).
    // ========================================================================
    input  logic         ip2hdm_aximm0_arvalid,
    input  logic [51:0]  ip2hdm_aximm0_araddr,
    input  logic [7:0]   ip2hdm_aximm0_arid,
    input  logic         ip2hdm_aximm0_awvalid,
    input  logic [51:0]  ip2hdm_aximm0_awaddr,
    input  logic [7:0]   ip2hdm_aximm0_awid,
    input  logic [63:0]  ip2hdm_aximm0_wstrb,
    input  logic         ip2hdm_aximm0_rready,
    input  logic         ip2hdm_aximm0_bready,
    input  logic         hdm2ip_aximm0_arready,
    input  logic         hdm2ip_aximm0_awready,
    input  logic         hdm2ip_aximm0_rvalid,
    input  logic         hdm2ip_aximm0_rlast,
    input  logic [1:0]   hdm2ip_aximm0_rresp,
    input  logic [7:0]   hdm2ip_aximm0_rid,
    input  logic         hdm2ip_aximm0_bvalid,
    input  logic [1:0]   hdm2ip_aximm0_bresp,
    input  logic [7:0]   hdm2ip_aximm0_bid
);

    // ========================================================================
    // Internal Signals - CLST Monitor Interface
    // ========================================================================
    logic [31:0] clst_address;
    logic        clst_read;
    logic        clst_write;
    logic [63:0] clst_writedata;
    logic [7:0]  clst_byteenable;
    logic [63:0] clst_readdata;
    logic        clst_readdatavalid;
    logic        clst_waitrequest;
    logic        clst_poison;
    
    // ========================================================================
    // Internal Signals - Test Register Interface
    // ========================================================================
    logic [31:0] testreg_address;
    logic        testreg_read;
    logic        testreg_write;
    logic [63:0] testreg_writedata;
    logic [7:0]  testreg_byteenable;
    logic [63:0] testreg_readdata;
    logic        testreg_readdatavalid;
    logic        testreg_waitrequest;
    logic        testreg_poison;
    
    // ========================================================================
    // Internal Signals - Traffic Generator Interface
    // ========================================================================
    logic [31:0] tgen_address;
    logic        tgen_read;
    logic        tgen_write;
    logic [63:0] tgen_writedata;
    logic [7:0]  tgen_byteenable;
    logic [63:0] tgen_readdata;
    logic        tgen_readdatavalid;
    logic        tgen_waitrequest;
    logic        tgen_poison;

    // ========================================================================
    // Internal Signals - HDM Monitor Interface (arbiter slave 3)
    // ========================================================================
    logic [31:0] hdm_address;
    logic        hdm_read;
    logic        hdm_write;
    logic [63:0] hdm_writedata;
    logic [7:0]  hdm_byteenable;
    logic [63:0] hdm_readdata;
    logic        hdm_readdatavalid;
    logic        hdm_waitrequest;
    logic        hdm_poison;

    // Shared timebase exported by clst_monitor -> hdm_monitor (st_clk domain).
    logic [CLST_TS_W-1:0] tb_ts_now;
    logic                 tb_global_running;
    logic                 tb_global_reset_strobe;

    // ========================================================================
    // Config Access Control
    // ========================================================================
    // Derived from address bit 21 for ED PF1 termination support
    logic config_access;
    assign config_access = address[21];
    
    // ========================================================================
    // Module Instantiations
    // ========================================================================
    
    // AVMM Arbiter - Routes host transactions to slaves based on address
    avmm_arb u_avmm_arb (
        .clk                (clk),
        .reset_n            (reset_n),
        
        // Master Interface (from Host)
        .m_address          (address),
        .m_read             (read),
        .m_write            (write),
        .m_writedata        (writedata),
        .m_byteenable       (byteenable),
        .m_readdata         (readdata),
        .m_readdatavalid    (readdatavalid),
        .m_waitrequest      (waitrequest),
        .m_poison           (poison),
        
        // Slave 0: CLST Monitor
        .s0_address         (clst_address),
        .s0_read            (clst_read),
        .s0_write           (clst_write),
        .s0_writedata       (clst_writedata),
        .s0_byteenable      (clst_byteenable),
        .s0_readdata        (clst_readdata),
        .s0_readdatavalid   (clst_readdatavalid),
        .s0_waitrequest     (clst_waitrequest),
        .s0_poison          (clst_poison),
        
        // Slave 1: Test Register
        .s1_address         (testreg_address),
        .s1_read            (testreg_read),
        .s1_write           (testreg_write),
        .s1_writedata       (testreg_writedata),
        .s1_byteenable      (testreg_byteenable),
        .s1_readdata        (testreg_readdata),
        .s1_readdatavalid   (testreg_readdatavalid),
        .s1_waitrequest     (testreg_waitrequest),
        .s1_poison          (testreg_poison),
        
        // Slave 2: Traffic Generator
        .s2_address         (tgen_address),
        .s2_read            (tgen_read),
        .s2_write           (tgen_write),
        .s2_writedata       (tgen_writedata),
        .s2_byteenable      (tgen_byteenable),
        .s2_readdata        (tgen_readdata),
        .s2_readdatavalid   (tgen_readdatavalid),
        .s2_waitrequest     (tgen_waitrequest),
        .s2_poison          (tgen_poison),

        // Slave 3: HDM Monitor
        .s3_address         (hdm_address),
        .s3_read            (hdm_read),
        .s3_write           (hdm_write),
        .s3_writedata       (hdm_writedata),
        .s3_byteenable      (hdm_byteenable),
        .s3_readdata        (hdm_readdata),
        .s3_readdatavalid   (hdm_readdatavalid),
        .s3_waitrequest     (hdm_waitrequest),
        .s3_poison          (hdm_poison)
    );
    
    // Test Register Module
    avmm_test_reg u_test_reg (
        .clk                (clk),
        .reset_n            (reset_n),
        
        // AVMM Slave Interface
        .address            (testreg_address),
        .read               (testreg_read),
        .write              (testreg_write),
        .writedata          (testreg_writedata),
        .byteenable         (testreg_byteenable),
        .readdata           (testreg_readdata),
        .readdatavalid      (testreg_readdatavalid),
        .waitrequest        (testreg_waitrequest),
        .poison             (testreg_poison),
        
        // Control
        .config_access      (config_access)
    );
    
    // Traffic Generator Module
    traffic_generator u_traffic_gen (
        .clk                (clk),
        .reset_n            (reset_n),
        .axi_clk            (axi_clk),
        .axi_reset_n        (axi_reset_n),

        // AVMM Slave Interface
        .address            (tgen_address),
        .read               (tgen_read),
        .write              (tgen_write),
        .writedata          (tgen_writedata),
        .byteenable         (tgen_byteenable),
        .readdata           (tgen_readdata),
        .readdatavalid      (tgen_readdatavalid),
        .waitrequest        (tgen_waitrequest),
        .poison             (tgen_poison),
        
        // AXI Manager Interface (to CXL IP)
        .axi1_awid          (axi1_awid),
        .axi1_awaddr        (axi1_awaddr),
        .axi1_awlen         (axi1_awlen),
        .axi1_awsize        (axi1_awsize),
        .axi1_awburst       (axi1_awburst),
        .axi1_awlock        (axi1_awlock),
        .axi1_awcache       (axi1_awcache),
        .axi1_awprot        (axi1_awprot),
        .axi1_awqos         (axi1_awqos),
        .axi1_awregion      (axi1_awregion),
        .axi1_awuser        (axi1_awuser),
        .axi1_awatop        (axi1_awatop),
        .axi1_awvalid       (axi1_awvalid),
        .axi1_awready       (axi1_awready),
        
        .axi1_wdata         (axi1_wdata),
        .axi1_wstrb         (axi1_wstrb),
        .axi1_wlast         (axi1_wlast),
        .axi1_wuser         (axi1_wuser),
        .axi1_wvalid        (axi1_wvalid),
        .axi1_wready        (axi1_wready),
        
        .axi1_bid           (axi1_bid),
        .axi1_bresp         (axi1_bresp),
        .axi1_buser         (axi1_buser),
        .axi1_bvalid        (axi1_bvalid),
        .axi1_bready        (axi1_bready),
        
        .axi1_arid          (axi1_arid),
        .axi1_araddr        (axi1_araddr),
        .axi1_arlen         (axi1_arlen),
        .axi1_arsize        (axi1_arsize),
        .axi1_arburst       (axi1_arburst),
        .axi1_arlock        (axi1_arlock),
        .axi1_arcache       (axi1_arcache),
        .axi1_arprot        (axi1_arprot),
        .axi1_arqos         (axi1_arqos),
        .axi1_arregion      (axi1_arregion),
        .axi1_aruser        (axi1_aruser),
        .axi1_arvalid       (axi1_arvalid),
        .axi1_arready       (axi1_arready),
        
        .axi1_rid           (axi1_rid),
        .axi1_rdata         (axi1_rdata),
        .axi1_rresp         (axi1_rresp),
        .axi1_rlast         (axi1_rlast),
        .axi1_ruser         (axi1_ruser),
        .axi1_rvalid        (axi1_rvalid),
        .axi1_rready        (axi1_rready),
        .axi0_awid          (axi0_awid),
        .axi0_awaddr        (axi0_awaddr),
        .axi0_awlen         (axi0_awlen),
        .axi0_awsize        (axi0_awsize),
        .axi0_awburst       (axi0_awburst),
        .axi0_awlock        (axi0_awlock),
        .axi0_awcache       (axi0_awcache),
        .axi0_awprot        (axi0_awprot),
        .axi0_awqos         (axi0_awqos),
        .axi0_awregion      (axi0_awregion),
        .axi0_awuser        (axi0_awuser),
        .axi0_awatop        (axi0_awatop),
        .axi0_awvalid       (axi0_awvalid),
        .axi0_awready       (axi0_awready),
        
        .axi0_wdata         (axi0_wdata),
        .axi0_wstrb         (axi0_wstrb),
        .axi0_wlast         (axi0_wlast),
        .axi0_wuser         (axi0_wuser),
        .axi0_wvalid        (axi0_wvalid),
        .axi0_wready        (axi0_wready),
        
        .axi0_bid           (axi0_bid),
        .axi0_bresp         (axi0_bresp),
        .axi0_buser         (axi0_buser),
        .axi0_bvalid        (axi0_bvalid),
        .axi0_bready        (axi0_bready),
        
        .axi0_arid          (axi0_arid),
        .axi0_araddr        (axi0_araddr),
        .axi0_arlen         (axi0_arlen),
        .axi0_arsize        (axi0_arsize),
        .axi0_arburst       (axi0_arburst),
        .axi0_arlock        (axi0_arlock),
        .axi0_arcache       (axi0_arcache),
        .axi0_arprot        (axi0_arprot),
        .axi0_arqos         (axi0_arqos),
        .axi0_arregion      (axi0_arregion),
        .axi0_aruser        (axi0_aruser),
        .axi0_arvalid       (axi0_arvalid),
        .axi0_arready       (axi0_arready),
        
        .axi0_rid           (axi0_rid),
        .axi0_rdata         (axi0_rdata),
        .axi0_rresp         (axi0_rresp),
        .axi0_rlast         (axi0_rlast),
        .axi0_ruser         (axi0_ruser),
        .axi0_rvalid        (axi0_rvalid),
        .axi0_rready        (axi0_rready),

        // shared timebase from clst_monitor -> TGEN self-report trace ring
        .ts_now             (tb_ts_now),
        .global_running     (tb_global_running),
        .global_reset_strobe(tb_global_reset_strobe)
    );

    // CLST Monitor Module
    clst_monitor u_clst_monitor (
        .clk                (clk),
        .reset_n            (reset_n),
        .st_clk             (axi_clk),
        .st_reset_n         (axi_reset_n),
        
        // AXI-ST Interfaces (pass-through)
        .ip2cafu_axistd0_tvalid  (ip2cafu_axistd0_tvalid),
        .ip2cafu_axistd0_tdata   (ip2cafu_axistd0_tdata),
        .ip2cafu_axistd0_tstrb   (ip2cafu_axistd0_tstrb),
        .ip2cafu_axistd0_tdest   (ip2cafu_axistd0_tdest),
        .ip2cafu_axistd0_tkeep   (ip2cafu_axistd0_tkeep),
        .ip2cafu_axistd0_tlast   (ip2cafu_axistd0_tlast),
        .ip2cafu_axistd0_tid     (ip2cafu_axistd0_tid),
        .ip2cafu_axistd0_tuser   (ip2cafu_axistd0_tuser),
        .cafu2ip_axistd0_tready  (cafu2ip_axistd0_tready),
        
        .ip2cafu_axisth0_tvalid  (ip2cafu_axisth0_tvalid),
        .ip2cafu_axisth0_tdata   (ip2cafu_axisth0_tdata),
        .ip2cafu_axisth0_tstrb   (ip2cafu_axisth0_tstrb),
        .ip2cafu_axisth0_tdest   (ip2cafu_axisth0_tdest),
        .ip2cafu_axisth0_tkeep   (ip2cafu_axisth0_tkeep),
        .ip2cafu_axisth0_tlast   (ip2cafu_axisth0_tlast),
        .ip2cafu_axisth0_tid     (ip2cafu_axisth0_tid),
        .ip2cafu_axisth0_tuser   (ip2cafu_axisth0_tuser),
        .cafu2ip_axisth0_tready  (cafu2ip_axisth0_tready),
        
        .ip2cafu_axistd1_tvalid  (ip2cafu_axistd1_tvalid),
        .ip2cafu_axistd1_tdata   (ip2cafu_axistd1_tdata),
        .ip2cafu_axistd1_tstrb   (ip2cafu_axistd1_tstrb),
        .ip2cafu_axistd1_tdest   (ip2cafu_axistd1_tdest),
        .ip2cafu_axistd1_tkeep   (ip2cafu_axistd1_tkeep),
        .ip2cafu_axistd1_tlast   (ip2cafu_axistd1_tlast),
        .ip2cafu_axistd1_tid     (ip2cafu_axistd1_tid),
        .ip2cafu_axistd1_tuser   (ip2cafu_axistd1_tuser),
        .cafu2ip_axistd1_tready  (cafu2ip_axistd1_tready),
        
        .ip2cafu_axisth1_tvalid  (ip2cafu_axisth1_tvalid),
        .ip2cafu_axisth1_tdata   (ip2cafu_axisth1_tdata),
        .ip2cafu_axisth1_tstrb   (ip2cafu_axisth1_tstrb),
        .ip2cafu_axisth1_tdest   (ip2cafu_axisth1_tdest),
        .ip2cafu_axisth1_tkeep   (ip2cafu_axisth1_tkeep),
        .ip2cafu_axisth1_tlast   (ip2cafu_axisth1_tlast),
        .ip2cafu_axisth1_tid     (ip2cafu_axisth1_tid),
        .ip2cafu_axisth1_tuser   (ip2cafu_axisth1_tuser),
        .cafu2ip_axisth1_tready  (cafu2ip_axisth1_tready),
        
        // AVMM Slave Interface (from arbiter)
        .address            (clst_address),
        .read               (clst_read),
        .write              (clst_write),
        .writedata          (clst_writedata),
        .byteenable         (clst_byteenable),
        .readdata           (clst_readdata),
        .readdatavalid      (clst_readdatavalid),
        .waitrequest        (clst_waitrequest),
        .poison             (clst_poison),

        // Shared timebase exports -> hdm_monitor
        .ts_now             (tb_ts_now),
        .global_running     (tb_global_running),
        .global_reset_strobe(tb_global_reset_strobe)
    );

    // HDM Monitor Module (4th arbiter slave; taps ip2hdm_aximm0). Capture runs
    // in the st_clk(=axi_clk) domain, stamped by clst_monitor's shared timer.
    hdm_monitor u_hdm_monitor (
        .clk                (clk),
        .reset_n            (reset_n),
        .st_clk             (axi_clk),
        .st_reset_n         (axi_reset_n),

        // shared timebase from clst_monitor
        .ts_now             (tb_ts_now),
        .global_running     (tb_global_running),
        .global_reset_strobe(tb_global_reset_strobe),

        // HDM AXI tap (request side ip2hdm_*, response side hdm2ip_*)
        .arvalid (ip2hdm_aximm0_arvalid), .arready (hdm2ip_aximm0_arready),
        .araddr  (ip2hdm_aximm0_araddr),  .arid    (ip2hdm_aximm0_arid),
        .awvalid (ip2hdm_aximm0_awvalid), .awready (hdm2ip_aximm0_awready),
        .awaddr  (ip2hdm_aximm0_awaddr),  .awid    (ip2hdm_aximm0_awid),
        .wstrb   (ip2hdm_aximm0_wstrb),
        .rvalid  (hdm2ip_aximm0_rvalid),  .rready  (ip2hdm_aximm0_rready),
        .rlast   (hdm2ip_aximm0_rlast),   .rresp   (hdm2ip_aximm0_rresp),
        .rid     (hdm2ip_aximm0_rid),
        .bvalid  (hdm2ip_aximm0_bvalid),  .bready  (ip2hdm_aximm0_bready),
        .bresp   (hdm2ip_aximm0_bresp),   .bid     (hdm2ip_aximm0_bid),

        // AVMM slave (from arbiter s3)
        .address            (hdm_address),
        .read               (hdm_read),
        .write              (hdm_write),
        .writedata          (hdm_writedata),
        .byteenable         (hdm_byteenable),
        .readdata           (hdm_readdata),
        .readdatavalid      (hdm_readdatavalid),
        .waitrequest        (hdm_waitrequest),
        .poison             (hdm_poison)
    );

`ifndef SYNTHESIS
    // ========================================================================
    // Simulation-Only Monitoring
    // ========================================================================
    initial begin
        $display("========================================");
        $display("  Traffic Monitor Initialized");
        $display("========================================");
        $display("Modules: 3");
        $display("  - AVMM Arbiter");
        $display("  - Test Register");
        $display("  - CLST Monitor");
        $display("  - Traffic Generator");
        $display("========================================");
        $display("Address Map:");
        $display("  Test Register:     0x%08h - 0x%08h", TEST_REG_BASE_ADDR, TEST_REG_END_ADDR);
        $display("  CLST Monitor:      0x%08h - 0x%08h", CLST_BASE_ADDR, CLST_END_ADDR);
        $display("  Traffic Generator: 0x%08h - 0x%08h", TGEN_BASE_ADDR, TGEN_END_ADDR);
        $display("========================================");
    end
    
    // Monitor module hierarchy
    always_ff @(posedge clk) begin
        if (reset_n && (read || write)) begin
            $display("[%0t] [TRAFFIC_MON] Host Access: addr=0x%08h %s", 
                     $time, address, read ? "READ" : "WRITE");
        end
    end
`endif

endmodule
