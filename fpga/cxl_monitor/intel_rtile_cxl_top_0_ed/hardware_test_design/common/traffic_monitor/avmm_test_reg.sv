/*
* AVMM Test Register Module
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 02/06/2026
* Description: Simple test register for AVMM interface verification
*/
`timescale 1ns/1ps
import traffic_monitor_pkg::*;
import avmm_test_reg_pkg::*;

module avmm_test_reg (
    input  logic        clk,
    input  logic        reset_n,
    
    // ========================================================================
    // AVMM Slave Interface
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
    // Optional Config Access Control
    // ========================================================================
    input  logic        config_access  // Enable ED termination register access
);

    // ========================================================================
    // Internal Signals
    // ========================================================================
    logic [31:0] csr_test_reg;      // Test register (read/write)
    logic [63:0] mask;              // Byte enable mask
    
    // ========================================================================
    // Byte Enable Mask Generation
    // ========================================================================
    assign mask[7:0]   = byteenable[0] ? 8'hFF : 8'h0;
    assign mask[15:8]  = byteenable[1] ? 8'hFF : 8'h0;
    assign mask[23:16] = byteenable[2] ? 8'hFF : 8'h0;
    assign mask[31:24] = byteenable[3] ? 8'hFF : 8'h0;
    assign mask[39:32] = byteenable[4] ? 8'hFF : 8'h0;
    assign mask[47:40] = byteenable[5] ? 8'hFF : 8'h0;
    assign mask[55:48] = byteenable[6] ? 8'hFF : 8'h0;
    assign mask[63:56] = byteenable[7] ? 8'hFF : 8'h0;
    
    // ========================================================================
    // AVMM Control Signals
    // ========================================================================

    
    // ========================================================================
    // Test Register Write Logic
    // ========================================================================
    always_ff @(posedge clk) begin
        if (!reset_n) begin
            csr_test_reg <= 32'h0;
        end else begin
            if (write && (address[21:0] == TEST_REG_ADDR) && !poison) begin
                // Masked write to test register
                csr_test_reg <= (writedata[31:0] & mask[31:0]) | 
                                (csr_test_reg & ~mask[31:0]);
            end
        end
    end

    
    // ========================================================================
    // Read Data Multiplexer
    // ========================================================================
    always_ff @(posedge clk) begin
        if (!reset_n) begin
            readdata <= 64'h0;
        end else begin
            if (read && (address[21:0] == TEST_REG_ADDR)) begin
                // Read test register (lower 32 bits)
                readdata <= {32'h0, csr_test_reg & mask[31:0]};
            end 
            else if (read && (address[21:0] == EX_CAP_HEADER_ADDR)) begin
                // Read extended capability header
                readdata <= EX_CAP_HEADER & mask;
            end 
            else if (read && (address[21:0] == TIMESTAMP_ADDR)) begin
                // Read timestamp
                readdata <= TIMESTAMP & mask;
            end 
            else if (read && (address[20:0] == ED_TERM_ADDR) && config_access) begin
                // ED PF1 capability chain termination
                readdata <= EX_CAP_HEADER & mask;
            end 
            else begin
                // Default: return zeros
                readdata <= 64'h0;
            end
        end
    end


//AVMM Control Logic. don't touch
enum int unsigned { IDLE = 0,WRITE = 2, READ = 4 } state, next_state;

always_comb begin : next_state_logic
   next_state = IDLE;
      case(state)
      IDLE    : begin 
                   if( write ) begin
                       next_state = WRITE;
                   end
                   else begin
                     if (read) begin  
                       next_state = READ;
                     end
                     else begin
                       next_state = IDLE;
                     end
                   end 
                end
      WRITE     : begin
                   next_state = IDLE;
                end
      READ      : begin
                   next_state = IDLE;
                end
      default : next_state = IDLE;
   endcase
end


always_comb begin
   case(state)
   IDLE    : begin
               waitrequest  = 1'b1;
               readdatavalid= 1'b0;
             end
   WRITE     : begin 
               waitrequest  = 1'b0;
               readdatavalid= 1'b0;
             end
   READ     : begin 
               waitrequest  = 1'b0;
               readdatavalid= 1'b1;
             end
   default : begin 
               waitrequest  = 1'b1;
               readdatavalid= 1'b0;
             end
   endcase
end

always_ff@(posedge clk) begin
    if(~reset_n) begin
        state <= IDLE;
    end
    else begin
        state <= next_state;
    end
end
    
    // ========================================================================
    // Assertions for Verification (Simulation Only)
    // ========================================================================
`ifndef SYNTHESIS
    // Check for X/Z propagation
    always_ff @(posedge clk) begin
        if (reset_n) begin
            if (read && $isunknown(address)) begin
                $error("[TEST_REG] Read with unknown address: %h", address);
            end
            if (write && $isunknown(address)) begin
                $error("[TEST_REG] Write with unknown address: %h", address);
            end
            if (write && $isunknown(writedata)) begin
                $warning("[TEST_REG] Write with unknown data: %h", writedata);
            end
        end
    end
    
    // Monitor test register writes
    always_ff @(posedge clk) begin
        if (reset_n && write && (address[21:0] == TEST_REG_ADDR) && !poison) begin
            $display("[%0t] [TEST_REG] Write: addr=0x%h data=0x%h -> reg=0x%h", 
                     $time, address, writedata[31:0], csr_test_reg);
        end
    end
    
    // Monitor test register reads
    always_ff @(posedge clk) begin
        if (reset_n && readdatavalid) begin
            $display("[%0t] [TEST_REG] Read: data=0x%h", $time, readdata);
        end
    end
`endif

endmodule
