/*
* Cache Line Status Tracker Data Ring Buffer (FWFT Version)
* Author: Peichen Guo
* Email: pguo36@wisc.edu
* Create on: 10/23/2025
* Description: 
* Rewritten for First-Word Fall-Through (FWFT) behavior.
* Data is available on pop_data as soon as pop_valid is high.
* pop_ready acts as an acknowledge to advance to the next data.
*/
`timescale 1ns/1ps
import clst_monitor_pkg::*;

module clst_monitor_ringbuf #(
    parameter type T = clst_regs_t, // entry type; default keeps CLST identical
    parameter int DEPTH = 16,	// use power-of-two (e.g., 16/32/64)
    parameter int DEPTH_W = $clog2(DEPTH)
) (
    input  logic			    clk,
    input  logic			    rst_n,

    // Synchronous flush (drains the buffer in one cycle)
    input  logic			    flush,

    // Write side (producer)
    input  logic			    push_valid,
    output logic			    push_ready,
    input  T			            push_data,

    // Read side (consumer)
    output logic			    pop_valid,
    input  logic			    pop_ready,
    output T			            pop_data,

    // Optional status
    output logic			    empty,
    output logic			    full,
    output logic [DEPTH_W:0]	occupancy
);

    // --------------------------------------------------------------------
    // Internal Signals
    // --------------------------------------------------------------------
    // Pointers width is DEPTH_W + 1 to support full/empty distinction
    // (MSB differs means full if LSBs match)
    logic [DEPTH_W:0] wpt; 
    logic [DEPTH_W:0] rpt;

    // Memory Storage (Infer Distributed RAM or Registers for small DEPTH)
    T	mem [DEPTH];

    // Helper for indexing
    wire [DEPTH_W-1:0] widx = wpt[DEPTH_W-1:0];
    wire [DEPTH_W-1:0] ridx = rpt[DEPTH_W-1:0];

    // --------------------------------------------------------------------
    // Status Logic
    // --------------------------------------------------------------------
    assign empty     = (wpt == rpt);
    assign full      = (wpt[DEPTH_W] != rpt[DEPTH_W]) && 
                       (wpt[DEPTH_W-1:0] == rpt[DEPTH_W-1:0]);
    assign occupancy = wpt - rpt;

    // --------------------------------------------------------------------
    // Write Logic (Standard Push)
    // --------------------------------------------------------------------
    assign push_ready = ~full;

    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            wpt <= '0;
        end else if (flush) begin
            wpt <= '0;
        end else begin
            if (push_valid && push_ready) begin
                mem[widx] <= push_data;
                wpt <= wpt + 1'b1;
            end
        end
    end

    // --------------------------------------------------------------------
    // Read Logic 
    // --------------------------------------------------------------------
    
    // Data is presented immediately when the FIFO is not empty.
    // Ideally assumes Distributed RAM (LUTRAM) or Registers for zero-latency read.
    assign pop_data = mem[ridx];

    // 2. Valid Logic:
    // If not empty, data is valid immediately.
    assign pop_valid = ~empty;

    // 3. Pointer Update:
    // 'pop_ready' is treated as an ACK. If valid and ready, consume the item.
    always_ff @(posedge clk or negedge rst_n) begin
        if (!rst_n) begin
            rpt <= '0;
        end else if (flush) begin
            rpt <= '0;
        end else begin
            if (pop_valid && pop_ready) begin
                rpt <= rpt + 1'b1;
            end
        end
    end

endmodule