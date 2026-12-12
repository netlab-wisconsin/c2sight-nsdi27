/*
* AVMM Arbiter Package
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 02/05/2026
* Description: Address map and constants for AVMM arbiter
*/
package avmm_arb_pkg;
    import traffic_monitor_pkg::*;
    // ========================================================================
    // Global AVMM Address Map
    // ========================================================================
    
    // ========================================================================
    // Test Register Address Range: 0x0000_0000 - 0x0000_001F
    // ========================================================================
    localparam int TEST_REG_BASE_ADDR = 32'h0000_0000;  // Test register base
    localparam int TEST_REG_ADDR_SIZE = 32'h0000_0020;  // 32 bytes address space
    localparam int TEST_REG_END_ADDR = TEST_REG_BASE_ADDR + TEST_REG_ADDR_SIZE;
    
    // ========================================================================
    // CLST Monitor Address Range: 0x0000_0080 - 0x0000_01FF
    //   0x080..0x0FF : global registers (broadcast CTRL / shared timer / status)
    //   0x100..0x1FF : per-channel data frames (64 B each, ch = addr[7:6])
    // ========================================================================
    localparam int CLST_GLOBAL_START    = 32'h0000_0080;
    localparam int CLST_GLOBAL_END      = 32'h0000_0100;
    localparam int CLST_DATA_START      = 32'h0000_0100;
    localparam int CLST_DATA_FRAME_SIZE = 64;       // 64 bytes per channel
    localparam int CLST_NUM_CHANNELS    = 4;
    localparam int CLST_DATA_END        = CLST_DATA_START + (CLST_DATA_FRAME_SIZE * CLST_NUM_CHANNELS);

    // Combined CLST range (kept as aliases for the arbiter)
    localparam int CLST_BASE_ADDR = CLST_GLOBAL_START;
    localparam int CLST_END_ADDR  = CLST_DATA_END;  // 0x200
    localparam int CLST_ADDR_SIZE = CLST_END_ADDR - CLST_BASE_ADDR;
    
    // ========================================================================
    // Traffic Generator Address Range: 0x0000_0200 - 0x0000_02FF
    // ========================================================================
    localparam int TGEN_BASE_ADDR = 32'h0000_0200;  // Traffic generator base (future)
    localparam int TGEN_ADDR_SIZE = 32'h0000_0100;  // 256 bytes address space
    localparam int TGEN_END_ADDR = TGEN_BASE_ADDR + TGEN_ADDR_SIZE;
    
    // ========================================================================
    // HDM Monitor Address Range: 0x0000_0300 - 0x0000_03FF
    //   The DCOH's physical DRAM accesses on the HDM AXI bus (unified event
    //   trace; was the reserved FUTURE_* range). 4th arbiter slave.
    // ========================================================================
    localparam int HDM_BASE_ADDR = 32'h0000_0300;
    localparam int HDM_ADDR_SIZE = 32'h0000_0100;
    localparam int HDM_END_ADDR  = HDM_BASE_ADDR + HDM_ADDR_SIZE;

    // ========================================================================
    // Traffic Generator WALKER banks: 0x0000_0400 - 0x0000_05FF
    //   Routed to the SAME slave as 0x200-0x2FF (SLAVE_TGEN). A second range
    //   rather than a wider first one because 0x300-0x3FF is hdm_monitor and
    //   the tgen range is full at 0x2F8 (TGEN_BSTAT_VAL).
    //   bank p = 0x400 + 0x100*p, p in {0,1} == addr[8]; offset = addr[7:0].
    //   See doc/specs/2026-08-22-device-cha-set-walker-ds.zh.md §4.1.
    // ========================================================================
    localparam int TGEN_WALK_BASE_ADDR = 32'h0000_0400;
    localparam int TGEN_WALK_END_ADDR  = 32'h0000_0600;

    // ========================================================================
    // Arbiter Configuration
    // ========================================================================
    localparam int NUM_SLAVES = 4; // test_register, clst_monitor, traffic_generator, hdm_monitor

    // Slave select encoding
    typedef enum logic [2:0] {
        SLAVE_NONE    = 3'd0,  // No slave selected (out of range)
        SLAVE_TESTREG = 3'd1,  // Test Register (0x0000-0x001F)
        SLAVE_CLST    = 3'd2,  // CLST Monitor (0x0080-0x01FF)
        SLAVE_TGEN    = 3'd3,  // Traffic Generator (0x0200-0x02FF
                               //   AND the walker banks 0x0400-0x05FF)
        SLAVE_HDM     = 3'd4   // HDM Monitor (0x0300-0x03FF)
    } slave_sel_t;
    
    // ========================================================================
    // Address Decode Function
    // ========================================================================
    function automatic slave_sel_t decode_address(logic [31:0] addr);
        if (addr >= TEST_REG_BASE_ADDR && addr < TEST_REG_END_ADDR)
            return SLAVE_TESTREG;
        else if (addr >= CLST_BASE_ADDR && addr < CLST_END_ADDR)
            return SLAVE_CLST;
        else if (addr >= TGEN_BASE_ADDR && addr < TGEN_END_ADDR)
            return SLAVE_TGEN;
        else if (addr >= TGEN_WALK_BASE_ADDR && addr < TGEN_WALK_END_ADDR)
            return SLAVE_TGEN;
        else if (addr >= HDM_BASE_ADDR && addr < HDM_END_ADDR)
            return SLAVE_HDM;
        else
            return SLAVE_NONE;
    endfunction

endpackage : avmm_arb_pkg
