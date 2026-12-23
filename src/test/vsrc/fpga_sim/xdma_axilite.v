/***************************************************************************************
* Copyright (c) 2025-2026 Beijing Institute of Open Source Chip (BOSC)
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
*
* DiffTest is licensed under Mulan PSL v2.
* You can use this software according to the terms and conditions of the Mulan PSL v2.
* You may obtain a copy of Mulan PSL v2 at:
*          http://license.coscl.org.cn/MulanPSL2
*
* THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
* EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
* MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
*
* See the Mulan PSL v2 for more details.
***************************************************************************************/
`include "DifftestMacros.svh"

// XDMA AXI4-Lite master software model.
// Poll requests and report completions synchronously on the simulator clock
// edge so control transfers never race with Verilator/VCS evaluation.
module xdma_axilite(
  input clock,
  input reset,

  output [31:0] awaddr,
  output        awvalid,
  input         awready,

  output [31:0] wdata,
  output [3:0]  wstrb,
  output        wvalid,
  input         wready,

  input  [1:0]  bresp,
  input         bvalid,
  output        bready,

  output [31:0] araddr,
  output        arvalid,
  input         arready,

  input  [31:0] rdata,
  input  [1:0]  rresp,
  input         rvalid,
  output        rready
);

import "DPI-C" function void v_xdma_axilite_poll(
  output bit          is_read,
  output int unsigned addr,
  output int unsigned data,
  output byte unsigned strb,
  output bit          valid
);

import "DPI-C" function void v_xdma_axilite_complete(
  input int unsigned read_data
);

localparam [1:0] AXIL_IDLE = 2'd0;
localparam [1:0] AXIL_WRITE = 2'd1;
localparam [1:0] AXIL_RESP = 2'd2;
localparam [1:0] AXIL_READ = 2'd3;

reg [1:0]  state;
reg [31:0] cmd_addr;
reg [31:0] cmd_data;
reg [3:0]  cmd_strb;
reg        poll_is_read;
reg [31:0] poll_addr;
reg [31:0] poll_data;
/* verilator lint_off UNUSED */
reg [7:0]  poll_strb;
/* verilator lint_on UNUSED */
reg        poll_valid;
reg        awvalid_r;
reg        wvalid_r;
reg        bready_r;
reg        arvalid_r;
reg        rready_r;

assign awaddr = cmd_addr;
assign awvalid = awvalid_r;
assign wdata = cmd_data;
assign wstrb = cmd_strb;
assign wvalid = wvalid_r;
assign bready = bready_r;

assign araddr = cmd_addr;
assign arvalid = arvalid_r;
assign rready = rready_r;

/* verilator lint_off UNUSED */
wire [1:0]  unused_bresp = bresp;
wire [1:0]  unused_rresp = rresp;
/* verilator lint_on UNUSED */

initial begin
  state = AXIL_IDLE;
  cmd_addr = 32'h0;
  cmd_data = 32'h0;
  cmd_strb = 4'h0;
  poll_is_read = 1'b0;
  poll_addr = 32'h0;
  poll_data = 32'h0;
  poll_strb = 8'h0;
  poll_valid = 1'b0;
  awvalid_r = 1'b0;
  wvalid_r = 1'b0;
  bready_r = 1'b0;
  arvalid_r = 1'b0;
  rready_r = 1'b0;
end

always @(posedge clock) begin
  if (reset) begin
    state <= AXIL_IDLE;
    cmd_addr <= 32'h0;
    cmd_data <= 32'h0;
    cmd_strb <= 4'h0;
    awvalid_r <= 1'b0;
    wvalid_r <= 1'b0;
    bready_r <= 1'b0;
    arvalid_r <= 1'b0;
    rready_r <= 1'b0;
  end
  else begin
    case (state)
      AXIL_IDLE: begin
        awvalid_r <= 1'b0;
        wvalid_r <= 1'b0;
        bready_r <= 1'b0;
        arvalid_r <= 1'b0;
        rready_r <= 1'b0;
        v_xdma_axilite_poll(poll_is_read, poll_addr, poll_data, poll_strb, poll_valid);
        if (poll_valid) begin
          cmd_addr <= poll_addr;
          cmd_data <= poll_data;
          cmd_strb <= poll_strb[3:0];
          if (poll_is_read) begin
            arvalid_r <= 1'b1;
            state <= AXIL_READ;
          end
          else begin
            awvalid_r <= 1'b1;
            wvalid_r <= 1'b1;
            state <= AXIL_WRITE;
          end
        end
      end
      AXIL_WRITE: begin
        if (awvalid_r && awready) begin
          awvalid_r <= 1'b0;
        end
        if (wvalid_r && wready) begin
          wvalid_r <= 1'b0;
        end
        if ((!awvalid_r || awready) && (!wvalid_r || wready)) begin
          bready_r <= 1'b1;
          state <= AXIL_RESP;
        end
      end
      AXIL_RESP: begin
        if (bvalid) begin
          bready_r <= 1'b0;
          state <= AXIL_IDLE;
          v_xdma_axilite_complete(32'h0);
        end
      end
      AXIL_READ: begin
        if (arvalid_r && arready) begin
          arvalid_r <= 1'b0;
          rready_r <= 1'b1;
        end
        if (rvalid) begin
          rready_r <= 1'b0;
          state <= AXIL_IDLE;
          v_xdma_axilite_complete(rdata);
        end
      end
      default: begin
        state <= AXIL_IDLE;
      end
    endcase
  end
end

endmodule
