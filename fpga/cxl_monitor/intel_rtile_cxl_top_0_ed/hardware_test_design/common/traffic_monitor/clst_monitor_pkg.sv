/*
* Cache Line Status Tracker Package
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 10/23/2025
*
* All registers are 64-bit and 8-byte aligned. The host must use 64-bit
* MMIO accesses only; 32-bit sub-word accesses are not supported.
*/
package clst_monitor_pkg;
    import traffic_monitor_pkg::*;
    import avmm_arb_pkg::*;

    // ========================================================================
    // Configuration
    // ========================================================================
    localparam int RING_BUFF_SIZE   = 1024;
    localparam int RING_BUFF_SIZE_W = $clog2(RING_BUFF_SIZE);
    localparam int CLST_NUM_CH      = 4;
    localparam int CLST_TS_W        = 48;   // shared cycle-counter timestamp width

    // ========================================================================
    // Per-channel Register Offsets (relative to channel base)
    //
    // Channel base address:  CLST_DATA_START + ch * CLST_CH_STRIDE
    // Channel index encoded in address[7:6].
    // ========================================================================
    localparam int CLST_CH_STRIDE          = 64; // bytes per channel
    localparam logic [5:0] CLST_OFF_CTRL        = 6'h00; // [WO]
    localparam logic [5:0] CLST_OFF_STATUS      = 6'h08; // [RO]
    localparam logic [5:0] CLST_OFF_TDATA_LO    = 6'h10; // [RO]
    localparam logic [5:0] CLST_OFF_TDATA_HI    = 6'h18; // [RO] {ts[47:0], 8'h0, tdata[71:64]}
    localparam logic [5:0] CLST_OFF_DBQ_DATA    = 6'h20; // [RO]
    localparam logic [5:0] CLST_OFF_BEAT_DONE   = 6'h28; // [WO]
    localparam logic [5:0] CLST_OFF_DBG_RB      = 6'h30; // [RO]
    localparam logic [5:0] CLST_OFF_DBG_FSM     = 6'h38; // [RO]

    // ========================================================================
    // Global Register Offsets (relative to CLST_GLOBAL_START = 0x080)
    //
    // Global CTRL is broadcast to every channel: writing START/STOP/RESET
    // here strobes all 4 per-channel state machines in lockstep so the
    // shared timer / beat timestamps line up. Per-channel CTRL (0x100+) is
    // still honored and OR-merged with the global strobe.
    // ========================================================================
    localparam logic [6:0] CLST_OFF_GLOBAL_CTRL    = 7'h00; // [WO] {NOP, START, STOP, RESET}
    localparam logic [6:0] CLST_OFF_GLOBAL_STATUS  = 7'h08; // [RO] [0] running
    localparam logic [6:0] CLST_OFF_GLOBAL_TIMER   = 7'h10; // [RO] live 48b timer (CDC'd)

    // ========================================================================
    // Global ingress filter (shared by all 4 channels). Beats are dropped at
    // push time (st_clk domain) so filtered traffic never consumes ring-buffer
    // space and is NOT counted as an overflow drop. All filters default off at
    // reset, so an unconfigured monitor captures everything as before.
    //   FILT_CTRL : [0] addr_filter_en, [1] noise_filter_en
    //   FILT_START: [51:0] window start, a 64 B-aligned BYTE address compared
    //               against tdata[51:0] (low 6 bits ignored)
    //   FILT_LEN  : [31:0] window length in cache lines; range = [start, start+len)
    // Noise = IP cache uninvolved (ip_orig==Invalid && ip_final==Invalid), which
    // also covers the all-zero "null" beats since they are a strict subset.
    // ========================================================================
    localparam logic [6:0] CLST_OFF_GLOBAL_FILT_CTRL  = 7'h18; // [RW]
    localparam logic [6:0] CLST_OFF_GLOBAL_FILT_START = 7'h20; // [RW]
    localparam logic [6:0] CLST_OFF_GLOBAL_FILT_LEN   = 7'h28; // [RW]
    localparam int CLST_FILT_START_W = 52;  // tdata[51:0] byte address
    localparam int CLST_FILT_LEN_W   = 32;  // cache-line count
    localparam int CLST_FILT_CL_W    = CLST_FILT_START_W - 6; // cache-line index width
    localparam int CLST_FILT_CTRL_ADDR_EN_BIT  = 0;
    localparam int CLST_FILT_CTRL_NOISE_EN_BIT = 1;

    // ========================================================================
    // TDATA_HI bit layout
    //   [7:0]    tdata[71:64]
    //   [15:8]   reserved (zero)
    //   [63:16]  per-beat timestamp (shared st_clk cycle counter, 48 bits)
    // ========================================================================
    localparam int CLST_TDATA_HI_TDATA_LSB = 0;
    localparam int CLST_TDATA_HI_TDATA_MSB = 7;
    localparam int CLST_TDATA_HI_TS_LSB    = 16;
    localparam int CLST_TDATA_HI_TS_MSB    = 63;

    // ========================================================================
    // CTRL command codes (writedata[1:0])
    // ========================================================================
    typedef enum logic [1:0] {
        CLST_CMD_NOP   = 2'd0,
        CLST_CMD_START = 2'd1,
        CLST_CMD_STOP  = 2'd2,
        CLST_CMD_RESET = 2'd3
    } clst_ctrl_cmd_e;

    // ========================================================================
    // STATUS layout
    //   [2:0]   state (clst_status_e)
    //   [8]     beat_valid
    //   [63:32] beat_seq (ringbuf head / pop count)
    // ========================================================================
    typedef enum logic [2:0] {
        CLST_STATE_IDLE     = 3'd0,
        CLST_STATE_RUNNING  = 3'd1,
        CLST_STATE_OVERFLOW = 3'd2,
        CLST_STATE_ERROR    = 3'd3
    } clst_status_e;

    localparam int CLST_STATUS_BEAT_VALID_BIT = 8;
    localparam int CLST_STATUS_SEQ_LSB        = 32;
    localparam int CLST_STATUS_SEQ_MSB        = 63;
    localparam int CLST_BEAT_SEQ_W            = CLST_STATUS_SEQ_MSB - CLST_STATUS_SEQ_LSB + 1;

    // ========================================================================
    // CLST Data Structure (one ring-buffer entry)
    // ========================================================================
    typedef struct packed {
        logic [CLST_TS_W-1:0] timestamp;     // st_clk cycle when this beat was captured
        logic [71:0]          tdata_raw;
        logic [31:0]          dbq_data_0;
        logic [31:0]          dbq_data_1;
    } clst_regs_t;

    // ========================================================================
    // Field Packing Constants (for dbq_data_0 and dbq_data_1)
    // ========================================================================
    localparam int STRB_LSB=0,  STRB_MSB=8;
    localparam int DEST_LSB=9,  DEST_MSB=11;
    localparam int KEEP_LSB=12, KEEP_MSB=20;
    localparam int LAST_BIT=0,  ID_LSB=1, ID_MSB=8, USER_LSB=9, USER_MSB=16;

    // ========================================================================
    // Packing/Unpacking Functions
    // ========================================================================
    // The `timestamp` arg defaults to 0 so existing testbenches that don't
    // care about the cycle counter keep compiling unchanged.
    function clst_regs_t clst_pack_from_signals(
        logic [71:0] tdata, logic [8:0] tstrb, logic [2:0] tdest,
        logic [8:0] tkeep, logic tlast, logic [7:0] tid, logic [7:0] tuser,
        logic [CLST_TS_W-1:0] timestamp = '0
    );
        clst_regs_t r;
        r.tdata_raw = tdata;
        r.timestamp = timestamp;
        r.dbq_data_0 = '0;
        r.dbq_data_0[STRB_MSB:STRB_LSB] = tstrb;
        r.dbq_data_0[DEST_MSB:DEST_LSB] = tdest;
        r.dbq_data_0[KEEP_MSB:KEEP_LSB] = tkeep;
        r.dbq_data_1 = '0;
        r.dbq_data_1[LAST_BIT]          = tlast;
        r.dbq_data_1[ID_MSB:ID_LSB]     = tid;
        r.dbq_data_1[USER_MSB:USER_LSB] = tuser;
        return r;
    endfunction

    function void clst_unpack_to_signals(
        clst_regs_t r,
        output logic [71:0] tdata, output logic [8:0] tstrb,
        output logic [2:0]  tdest, output logic [8:0] tkeep,
        output logic        tlast, output logic [7:0] tid,
        output logic [7:0]  tuser,
        output logic [CLST_TS_W-1:0] timestamp
    );
        tdata = r.tdata_raw;
        tstrb = r.dbq_data_0[STRB_MSB:STRB_LSB];
        tdest = r.dbq_data_0[DEST_MSB:DEST_LSB];
        tkeep = r.dbq_data_0[KEEP_MSB:KEEP_LSB];
        tlast = r.dbq_data_1[LAST_BIT];
        tid   = r.dbq_data_1[ID_MSB:ID_LSB];
        tuser = r.dbq_data_1[USER_MSB:USER_LSB];
        timestamp = r.timestamp;
    endfunction
endpackage : clst_monitor_pkg
