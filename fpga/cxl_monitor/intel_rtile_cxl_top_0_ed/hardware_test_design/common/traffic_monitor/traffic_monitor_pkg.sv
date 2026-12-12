/*
* Traffic Monitor Package
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 02/06/2026
* Description: Global macros and constants for traffic monitor subsystem
*/
package traffic_monitor_pkg;

    // ========================================================================
    // Global Macros
    // ========================================================================
    
    // PCIe Extended Capability header returned at EX_CAP_HEADER_ADDR.
    // Bits [15:0]  = Extended Capability ID  (0x000B = PCIe VSEC)
    // Bits [19:16] = Capability Version      (1)
    // Bits [31:20] = Next Capability Pointer  (0x000 = end of chain)
    // Upper 32 bits = VSEC header (VSEC ID 0x0001, Rev 0, Length 0x14)
    // The old clst_monitor-alone design returned 0x0 here (end-of-chain),
    // which was safe.  If the Intel R-tile IP does not forward config-space
    // reads through ip2csr_avmm, this value is never seen during enumeration
    // and only matters for the driver.  If enumeration still fails after the
    // avmm_arb fix, revert to 64'h0 to eliminate this register as a factor.
    localparam logic [63:0] EX_CAP_HEADER = 64'h2026_0908_0954_000B;
    // Timestamp value returned at TIMESTAMP_ADDR.
    // Bits [31:0] = Timestamp (cycles since power-up)
    localparam logic [63:0] TIMESTAMP = 64'h2026_0910_0240;

    `define SYNTHESIS

    
endpackage : traffic_monitor_pkg
