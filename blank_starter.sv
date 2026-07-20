`default_nettype none

module trading_agent(
    input wire clk,
    input wire rst_n,
    input wire md_valid,
    input wire [15:0] best_bid_px,
    input wire [15:0] best_bid_qty,
    input wire [15:0] best_ask_px,
    input wire [15:0] best_ask_qty,
    input wire [15:0] last_trade_px,
    input wire [15:0] last_trade_qty,
    input wire signed [15:0] signal,
    input wire signed [15:0] inventory,
    input wire signed [31:0] cash,
    input wire fill_valid,
    input wire [1:0] fill_slot,
    input wire [2:0] fill_type,
    input wire [15:0] fill_px,
    input wire [15:0] fill_qty,

    output reg out_valid,
    output reg [1:0] action,
    output reg order_side,
    output reg [15:0] order_px,
    output reg [15:0] order_qty,
    output reg [1:0] order_slot
);

    always @(posedge clk) begin
        if (!rst_n) begin
            out_valid <= 1'b0;
            action <= 2'b00;
            order_side <= 1'b0;
            order_px <= 16'd0;
            order_qty <= 16'd0;
            order_slot <= 2'd0;
        end else begin 
            out_valid <= 1'b0;
            action <= 2'b00;
        end
    end

endmodule

`default_nettype wire
