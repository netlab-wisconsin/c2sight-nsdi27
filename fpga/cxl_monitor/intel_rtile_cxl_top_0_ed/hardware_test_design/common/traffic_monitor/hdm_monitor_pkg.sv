/*
* HDM Monitor Package
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 06/26/2026
* Description:
*   Entry format + AVMM frame offsets for the HDM-AXI access monitor (the 4th
*   avmm_arb slave, added for the unified event trace). The HDM monitor taps
*   the DCOH's physical DRAM accesses on the ip2hdm_aximm0 bus.
*
*   This is HAND-SYNCED with the host mirror include/hdm_monitor.h (no codegen):
*   hdm_data_lo()/hdm_data_hi() here MUST be the exact inverse of hdm_decode()
*   there. Keep the two adjacent in review. The host unit test
*   src/test/trace_decode_test.c pins the exact bit layout.
*/
`timescale 1ns/1ps
package hdm_monitor_pkg;
    import avmm_arb_pkg::*;   // HDM_BASE_ADDR

    localparam int HDM_RING_SIZE = 1024;  // matches RING_BUFF_SIZE; ample for serial ops
    localparam int HDM_TS_W      = 48;    // shared cycle-counter timestamp width

    // Frame offsets relative to HDM_BASE_ADDR (0x300). Mirror hdm_monitor.h.
    // No per-frame CTRL: the HDM monitor is gated by the CLST 0x080 global
    // run-control. No DBQ word: the HDM AXI bus has no AXI-ST sidebands.
    localparam logic [7:0] HDM_OFF_STATUS    = 8'h08; // [RO] [2:0]state,[8]beat_valid,[63:32]seq
    localparam logic [7:0] HDM_OFF_DATA_LO   = 8'h10; // [RO] hdm_evt_t non-ts bits (V[62:0])
    localparam logic [7:0] HDM_OFF_DATA_HI   = 8'h18; // [RO] {ts[47:0], 16'h0}
    localparam logic [7:0] HDM_OFF_BEAT_DONE = 8'h28; // [WO] write 1 to pop

    // ---- Optional address-range filter (mirrors the CLST 0x80 filter block).
    // NOTE: the window is in HDM *device-offset* line space (a{r,w}addr[51:6]),
    // NOT the CXL PA — the host must supply a device-offset window. Default off
    // (addr_en=0) -> capture every beat. There is no noise filter (every HDM
    // beat is a real DRAM access). R/B carry no address, so they are gated by an
    // id-match scoreboard against the AR/AW that passed the window.
    localparam logic [7:0] HDM_OFF_FILT_CTRL  = 8'h30; // [RW] [0] addr_en
    localparam logic [7:0] HDM_OFF_FILT_START = 8'h38; // [RW] [51:0] 64B-aligned device-offset byte addr
    localparam logic [7:0] HDM_OFF_FILT_LEN   = 8'h40; // [RW] [31:0] window length in cache lines
    localparam int HDM_FILT_START_W          = 52;
    localparam int HDM_FILT_LEN_W            = 32;
    localparam int HDM_FILT_CL_W             = HDM_FILT_START_W - 6; // 46 (line index)
    localparam int HDM_FILT_CTRL_ADDR_EN_BIT = 0;

    typedef enum logic [1:0] {
        HDM_PH_AR = 2'd0,  // arvalid & arready          (DRAM read issued)
        HDM_PH_R  = 2'd1,  // rvalid & rready & rlast    (DRAM read data back)
        HDM_PH_AW = 2'd2,  // awvalid & awready          (DRAM write issued)
        HDM_PH_B  = 2'd3   // bvalid & bready            (DRAM write committed)
    } hdm_phase_e;

    // One captured HDM-AXI beat. 63 non-ts bits -> fits DATA_LO[63:0]; the
    // 48-bit shared timestamp is read at DATA_HI[63:16] (mirrors CLST).
    typedef struct packed {
        logic [HDM_TS_W-1:0] timestamp; // 48  shared ts_now
        logic [1:0]          phase;     //  2  hdm_phase_e
        logic [45:0]         addr;      // 46  a{r,w}addr[51:6] (line addr)
        logic [11:0]         id;        // 12  a{r,w}id / {r,b}id
        logic [1:0]          resp;      //  2  rresp/bresp on R/B
        logic                wpartial;  //  1  AW: wstrb != all-ones
    } hdm_evt_t;

    // DATA_LO packing — MUST match hdm_decode() in include/hdm_monitor.h:
    //   [62] wpartial, [61:60] resp, [59:48] id, [47:2] addr, [1:0] phase
    function automatic logic [63:0] hdm_data_lo(hdm_evt_t e);
        return {e.wpartial, e.resp, e.id, e.addr, e.phase}; // 1+2+12+46+2 = 63
    endfunction
    // DATA_HI = {ts[47:0], 16'h0} -> ts read at [63:16].
    function automatic logic [63:0] hdm_data_hi(hdm_evt_t e);
        return {e.timestamp, 16'h0};
    endfunction
endpackage : hdm_monitor_pkg
