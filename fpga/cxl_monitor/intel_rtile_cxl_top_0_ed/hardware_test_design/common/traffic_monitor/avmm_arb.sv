/*
* AVMM Arbiter
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 02/05/2026
* Description: Address-based AVMM arbiter for routing host transactions
*              to multiple slave modules (clst_monitor, traffic_generator, etc.)
*/
`timescale 1ns/1ps
import avmm_arb_pkg::*;

module avmm_arb (
    input  logic        clk,
    input  logic        reset_n,
    
    // ========================================================================
    // Master Interface (from Host)
    // ========================================================================
    input  logic [31:0] m_address,
    input  logic        m_read,
    input  logic        m_write,
    input  logic [63:0] m_writedata,
    input  logic [7:0]  m_byteenable,
    output logic [63:0] m_readdata,
    output logic        m_readdatavalid,
    output logic        m_waitrequest,
    input  logic        m_poison,
    
    // ========================================================================
    // Slave Interface 0: CLST Monitor
    // ========================================================================
    output logic [31:0] s0_address,
    output logic        s0_read,
    output logic        s0_write,
    output logic [63:0] s0_writedata,
    output logic [7:0]  s0_byteenable,
    input  logic [63:0] s0_readdata,
    input  logic        s0_readdatavalid,
    input  logic        s0_waitrequest,
    output logic        s0_poison,
    
    // ========================================================================
    // Slave Interface 1: Test Register
    // ========================================================================
    output logic [31:0] s1_address,
    output logic        s1_read,
    output logic        s1_write,
    output logic [63:0] s1_writedata,
    output logic [7:0]  s1_byteenable,
    input  logic [63:0] s1_readdata,
    input  logic        s1_readdatavalid,
    input  logic        s1_waitrequest,
    output logic        s1_poison,
    
    // ========================================================================
    // Slave Interface 2: Traffic Generator
    // ========================================================================
    output logic [31:0] s2_address,
    output logic        s2_read,
    output logic        s2_write,
    output logic [63:0] s2_writedata,
    output logic [7:0]  s2_byteenable,
    input  logic [63:0] s2_readdata,
    input  logic        s2_readdatavalid,
    input  logic        s2_waitrequest,
    output logic        s2_poison,

    // ========================================================================
    // Slave Interface 3: HDM Monitor (0x300-0x3FF)
    // ========================================================================
    output logic [31:0] s3_address,
    output logic        s3_read,
    output logic        s3_write,
    output logic [63:0] s3_writedata,
    output logic [7:0]  s3_byteenable,
    input  logic [63:0] s3_readdata,
    input  logic        s3_readdatavalid,
    input  logic        s3_waitrequest,
    output logic        s3_poison
);

    // ========================================================================
    // Internal Signals
    // ========================================================================
    slave_sel_t current_slave;      // Currently addressed slave
    slave_sel_t pending_read_slave; // Track which slave will return read data
    logic       read_pending;       // Track if read is in flight
    // True when the currently-addressed slave asserts readdatavalid in the
    // same cycle as waitrequest deasserts (clst_monitor / traffic_generator
    // style: state READ simultaneously sets waitrequest=0 and readdatavalid=1).
    // When this is set we must NOT raise read_pending because the data is
    // already on the bus this cycle.
    logic       same_cycle_rdv;
    
    // ========================================================================
    // Address Decode
    // ========================================================================
    // DEBUG (2026-04-16): TGEN slave is force-disabled to isolate the
    // PCIe enumeration regression. Accesses into the TGEN address range
    // are demoted to SLAVE_NONE, so the host gets the immediate
    // BAD-pattern error response and s2_* stays deasserted.
    // Revert by removing the override below once the real bug is found.
    always_comb begin
        current_slave = decode_address(m_address);
    end
    // ========================================================================
    // Command Routing (Read/Write/Address/Data)
    // ========================================================================
    always_comb begin
        // Default: Deassert all slave interfaces
        s0_address    = m_address;
        s0_read       = 1'b0;
        s0_write      = 1'b0;
        s0_writedata  = m_writedata;
        s0_byteenable = m_byteenable;
        s0_poison     = m_poison;
        
        s1_address    = m_address;
        s1_read       = 1'b0;
        s1_write      = 1'b0;
        s1_writedata  = m_writedata;
        s1_byteenable = m_byteenable;
        s1_poison     = m_poison;
        
        s2_address    = m_address;
        s2_read       = 1'b0;
        s2_write      = 1'b0;
        s2_writedata  = m_writedata;
        s2_byteenable = m_byteenable;
        s2_poison     = m_poison;

        s3_address    = m_address;
        s3_read       = 1'b0;
        s3_write      = 1'b0;
        s3_writedata  = m_writedata;
        s3_byteenable = m_byteenable;
        s3_poison     = m_poison;

        // Route to selected slave
        case (current_slave)
            SLAVE_CLST: begin
                s0_read  = m_read;
                s0_write = m_write;
            end
            SLAVE_TESTREG: begin
                s1_read  = m_read;
                s1_write = m_write;
            end
            SLAVE_TGEN: begin
                s2_read  = m_read;
                s2_write = m_write;
            end
            SLAVE_HDM: begin
                s3_read  = m_read;
                s3_write = m_write;
            end
            default: begin
                // No slave selected - signals already deasserted
            end
        endcase
    end
    
    // ========================================================================
    // Waitrequest Routing
    // ========================================================================
    always_comb begin
        case (current_slave)
            SLAVE_CLST:    m_waitrequest = s0_waitrequest;
            SLAVE_TESTREG: m_waitrequest = s1_waitrequest;
            SLAVE_TGEN:    m_waitrequest = s2_waitrequest;
            SLAVE_HDM:     m_waitrequest = s3_waitrequest;
            default:       m_waitrequest = 1'b0; // No wait for invalid address
        endcase
    end
    
    // ========================================================================
    // Same-cycle readdatavalid detection
    // ========================================================================
    // clst_monitor and traffic_generator use an FSM where READ state
    // simultaneously deasserts waitrequest and asserts readdatavalid.
    // avmm_test_reg has waitrequest=0 always but readdatavalid is registered
    // (1 cycle latency), so same_cycle_rdv is 0 for it and read_pending is
    // used normally.
    always_comb begin
        case (current_slave)
            SLAVE_CLST:    same_cycle_rdv = s0_readdatavalid;
            SLAVE_TESTREG: same_cycle_rdv = s1_readdatavalid;
            SLAVE_TGEN:    same_cycle_rdv = s2_readdatavalid;
            SLAVE_HDM:     same_cycle_rdv = s3_readdatavalid;
            default:       same_cycle_rdv = 1'b1; // SLAVE_NONE responds immediately
        endcase
    end

    // ========================================================================
    // Track Pending Read for Response Routing
    // ========================================================================
    always_ff @(posedge clk or negedge reset_n) begin
        if (!reset_n) begin
            read_pending       <= 1'b0;
            pending_read_slave <= SLAVE_NONE;
        end else begin
            if (m_read && !m_waitrequest) begin
                // Only pend if the slave did NOT already deliver readdatavalid
                // this cycle (same-cycle response).  If same_cycle_rdv=1 the
                // data is already on m_readdata via the comb path below; no
                // pending needed and raising it would cause a deadlock.
                if (!same_cycle_rdv) begin
                    read_pending       <= 1'b1;
                    pending_read_slave <= current_slave;
                end
            end
            // Clear pending when read data returns
            else if (read_pending && m_readdatavalid) begin
                read_pending       <= 1'b0;
                pending_read_slave <= SLAVE_NONE;
            end
        end
    end

    // ========================================================================
    // Read Data and Valid Routing
    // ========================================================================
    always_comb begin
        // Default response for invalid addresses
        m_readdata      = 64'hDEAD_BEEF_DEAD_BEEF;
        m_readdatavalid = 1'b0;

        if (read_pending) begin
            // Route response from the slave that was read (pipelined latency)
            case (pending_read_slave)
                SLAVE_CLST: begin
                    m_readdata      = s0_readdata;
                    m_readdatavalid = s0_readdatavalid;
                end
                SLAVE_TESTREG: begin
                    m_readdata      = s1_readdata;
                    m_readdatavalid = s1_readdatavalid;
                end
                SLAVE_TGEN: begin
                    m_readdata      = s2_readdata;
                    m_readdatavalid = s2_readdatavalid;
                end
                SLAVE_HDM: begin
                    m_readdata      = s3_readdata;
                    m_readdatavalid = s3_readdatavalid;
                end
                default: begin
                    m_readdata      = 64'h0;
                    m_readdatavalid = 1'b1;
                end
            endcase
        end else if (m_read && !m_waitrequest) begin
            // Pass through same-cycle readdatavalid (zero-extra-latency slaves
            // like clst_monitor, and SLAVE_NONE immediate error).
            case (current_slave)
                SLAVE_CLST: begin
                    m_readdata      = s0_readdata;
                    m_readdatavalid = s0_readdatavalid;
                end
                SLAVE_TESTREG: begin
                    m_readdata      = s1_readdata;
                    m_readdatavalid = s1_readdatavalid;
                end
                SLAVE_TGEN: begin
                    m_readdata      = s2_readdata;
                    m_readdatavalid = s2_readdatavalid;
                end
                SLAVE_HDM: begin
                    m_readdata      = s3_readdata;
                    m_readdatavalid = s3_readdatavalid;
                end
                default: begin // SLAVE_NONE
                    m_readdata      = 64'h0;
                    m_readdatavalid = 1'b1;
                end
            endcase
        end
    end
    
    // ========================================================================
    // Assertions for Debug (Simulation Only)
    // ========================================================================
`ifndef SYNTHESIS
    // Check for simultaneous readdatavalid from multiple slaves
    always_ff @(posedge clk) begin
        if (reset_n) begin
            if ($countones({s0_readdatavalid, s1_readdatavalid, s2_readdatavalid, s3_readdatavalid}) > 1) begin
                $error("[AVMM_ARB] Multiple slaves asserted readdatavalid simultaneously!");
            end
        end
    end
    
    // Warn about accesses to unmapped addresses
    always_ff @(posedge clk) begin
        if (reset_n && (m_read || m_write) && !m_waitrequest) begin
            if (current_slave == SLAVE_NONE) begin
                $warning("[AVMM_ARB] Access to unmapped address: 0x%08h", m_address);
            end
        end
    end
    
    // Monitor slave selection
    always_ff @(posedge clk) begin
        if (reset_n && (m_read || m_write) && !m_waitrequest) begin
            case (current_slave)
                SLAVE_CLST:    $display("[%0t] [AVMM_ARB] Access to CLST Monitor: addr=0x%h", $time, m_address);
                SLAVE_TESTREG: $display("[%0t] [AVMM_ARB] Access to Test Register: addr=0x%h", $time, m_address);
                SLAVE_TGEN:    $display("[%0t] [AVMM_ARB] Access to Traffic Generator: addr=0x%h", $time, m_address);
                SLAVE_HDM:     $display("[%0t] [AVMM_ARB] Access to HDM Monitor: addr=0x%h", $time, m_address);
                default:       /* Already warned above */;
            endcase
        end
    end
`endif

endmodule
