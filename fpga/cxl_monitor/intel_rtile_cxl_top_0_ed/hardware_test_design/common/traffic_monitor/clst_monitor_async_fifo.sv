/*
* Cache Line Status Tracker async FIFO
*
* Write side is the CXL IP/PLD clock domain. Read side is the CSR/AVMM
* clock domain. The synthesis path uses Intel's dcfifo megafunction; the
* behavioral path keeps standalone unit tests independent of altera_mf.
*/
`timescale 1ns/1ps
import clst_monitor_pkg::*;

module clst_monitor_async_fifo #(
    parameter type T = clst_regs_t, // entry type; default keeps CLST identical
    parameter int DEPTH   = RING_BUFF_SIZE,
    parameter int DEPTH_W = RING_BUFF_SIZE_W
) (
    input  logic                    wr_clk,
    input  logic                    wr_rst_n,
    input  logic                    rd_clk,
    input  logic                    rd_rst_n,
    input  logic                    aclr,

    input  logic                    push_valid,
    output logic                    push_ready,
    input  T                        push_data,

    output logic                    pop_valid,
    input  logic                    pop_ready,
    output T                        pop_data,

    output logic                    empty,
    output logic                    full,
    output logic [DEPTH_W:0]        occupancy
);

    localparam int DATA_W = $bits(T);

`ifdef SYNTHESIS
    logic [DATA_W-1:0] fifo_din;
    logic [DATA_W-1:0] fifo_dout;
    logic              fifo_empty;
    logic              fifo_full;
    logic [DEPTH_W-1:0] rdusedw;
    logic              fifo_aclr;

    assign fifo_din  = push_data;
    assign pop_data  = T'(fifo_dout);
    assign fifo_aclr = aclr | ~wr_rst_n | ~rd_rst_n;

    dcfifo dcfifo_component (
        .data    (fifo_din),
        .wrreq   (push_valid & ~fifo_full),
        .rdreq   (pop_ready  & ~fifo_empty),
        .wrclk   (wr_clk),
        .rdclk   (rd_clk),
        .aclr    (fifo_aclr),
        .q       (fifo_dout),
        .rdempty (fifo_empty),
        .wrfull  (fifo_full),
        .rdusedw (rdusedw)
    );
    defparam
        dcfifo_component.intended_device_family = "Agilex 7",
        dcfifo_component.lpm_numwords           = DEPTH,
        dcfifo_component.lpm_showahead          = "ON",
        dcfifo_component.lpm_type               = "dcfifo",
        dcfifo_component.lpm_width              = DATA_W,
        dcfifo_component.lpm_widthu             = DEPTH_W,
        dcfifo_component.overflow_checking      = "ON",
        dcfifo_component.rdsync_delaypipe       = 5,
        dcfifo_component.underflow_checking     = "ON",
        dcfifo_component.use_eab                = "ON",
        dcfifo_component.wrsync_delaypipe       = 5;

    logic full_meta, full_rd;
    always_ff @(posedge rd_clk or negedge rd_rst_n) begin
        if (!rd_rst_n) begin
            full_meta <= 1'b0;
            full_rd   <= 1'b0;
        end else begin
            full_meta <= fifo_full;
            full_rd   <= full_meta;
        end
    end

    assign push_ready = ~fifo_full;
    assign pop_valid  = ~fifo_empty;
    assign empty      = fifo_empty;
    assign full       = full_rd;
    assign occupancy  = full_rd ? (DEPTH_W+1)'(DEPTH) : {1'b0, rdusedw};

`else
    // Behavioral async FIFO for simulation. This is a conventional Gray-code
    // FIFO model with first-word fall-through read semantics.
    T mem [DEPTH];

    logic [DEPTH_W:0] wr_bin, wr_bin_next;
    logic [DEPTH_W:0] wr_gray, wr_gray_next;
    logic [DEPTH_W:0] rd_bin, rd_bin_next;
    logic [DEPTH_W:0] rd_gray, rd_gray_next;

    logic [DEPTH_W:0] rd_gray_wrclk_meta, rd_gray_wrclk;
    logic [DEPTH_W:0] wr_gray_rdclk_meta, wr_gray_rdclk;

    function automatic logic [DEPTH_W:0] bin2gray(input logic [DEPTH_W:0] b);
        return (b >> 1) ^ b;
    endfunction

    function automatic logic [DEPTH_W:0] gray2bin(input logic [DEPTH_W:0] g);
        logic [DEPTH_W:0] b;
        b[DEPTH_W] = g[DEPTH_W];
        for (int k = DEPTH_W - 1; k >= 0; k--) begin
            b[k] = b[k+1] ^ g[k];
        end
        return b;
    endfunction

    logic wr_full;
    wire do_push = push_valid & ~wr_full;
    wire do_pop  = pop_ready  & pop_valid;

    assign wr_bin_next  = wr_bin + (do_push ? 1'b1 : 1'b0);
    assign wr_gray_next = bin2gray(wr_bin_next);
    assign rd_bin_next  = rd_bin + (do_pop ? 1'b1 : 1'b0);
    assign rd_gray_next = bin2gray(rd_bin_next);

    wire wr_full_next = (wr_gray_next ==
                         {~rd_gray_wrclk[DEPTH_W:DEPTH_W-1],
                           rd_gray_wrclk[DEPTH_W-2:0]});
    assign push_ready = ~wr_full;
    assign pop_valid  = (rd_gray != wr_gray_rdclk);
    assign empty      = ~pop_valid;

    logic full_meta, full_rd;
    always_ff @(posedge rd_clk or negedge rd_rst_n) begin
        if (!rd_rst_n) begin
            full_meta <= 1'b0;
            full_rd   <= 1'b0;
        end else begin
            full_meta <= wr_full;
            full_rd   <= full_meta;
        end
    end
    assign full = full_rd;

    assign pop_data = mem[rd_bin[DEPTH_W-1:0]];

    wire [DEPTH_W:0] wr_bin_seen_rd = gray2bin(wr_gray_rdclk);
    assign occupancy = wr_bin_seen_rd - rd_bin;

    always_ff @(posedge wr_clk or posedge aclr or negedge wr_rst_n) begin
        if (aclr || !wr_rst_n) begin
            wr_bin  <= '0;
            wr_gray <= '0;
            wr_full <= 1'b0;
        end else begin
            if (do_push)
                mem[wr_bin[DEPTH_W-1:0]] <= push_data;
            wr_bin  <= wr_bin_next;
            wr_gray <= wr_gray_next;
            wr_full <= wr_full_next;
        end
    end

    always_ff @(posedge rd_clk or posedge aclr or negedge rd_rst_n) begin
        if (aclr || !rd_rst_n) begin
            rd_bin  <= '0;
            rd_gray <= '0;
        end else begin
            rd_bin  <= rd_bin_next;
            rd_gray <= rd_gray_next;
        end
    end

    always_ff @(posedge wr_clk or posedge aclr or negedge wr_rst_n) begin
        if (aclr || !wr_rst_n) begin
            rd_gray_wrclk_meta <= '0;
            rd_gray_wrclk      <= '0;
        end else begin
            rd_gray_wrclk_meta <= rd_gray;
            rd_gray_wrclk      <= rd_gray_wrclk_meta;
        end
    end

    always_ff @(posedge rd_clk or posedge aclr or negedge rd_rst_n) begin
        if (aclr || !rd_rst_n) begin
            wr_gray_rdclk_meta <= '0;
            wr_gray_rdclk      <= '0;
        end else begin
            wr_gray_rdclk_meta <= wr_gray;
            wr_gray_rdclk      <= wr_gray_rdclk_meta;
        end
    end
`endif

endmodule
