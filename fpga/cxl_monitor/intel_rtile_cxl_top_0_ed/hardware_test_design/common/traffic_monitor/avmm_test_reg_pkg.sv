/*
* AVMM Test Register Package
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 02/06/2026
* Description: Constants for AVMM test register module
*/
package avmm_test_reg_pkg;
    // Import global macros and address map
    import traffic_monitor_pkg::*;
    import avmm_arb_pkg::*;

    // ========================================================================
    // Test Register Address Map
    // ========================================================================
    // Note: TEST_REG_BASE_ADDR and TEST_REG_END_ADDR are defined in avmm_arb_pkg
    localparam TEST_REG_ADDR      = 22'h0000;       // Test register (read/write)
    localparam EX_CAP_HEADER_ADDR = 22'h0008;       // Extended capability header (read-only)
    localparam TIMESTAMP_ADDR     = 22'h0010;       // Timestamp (read-only)
    localparam ED_TERM_ADDR       = 21'h00E00;      // ED PF1 termination address
    
    // Note: EX_CAP_HEADER is defined in traffic_monitor_pkg
    // Note: TIMESTAMP is defined in traffic_monitor_pkg
    
endpackage : avmm_test_reg_pkg
