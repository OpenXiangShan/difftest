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

// XDMA C2H AXI-Stream software model.
// Gate axi_tready on host read availability so C2H never blocks the simulator
// thread while the host is issuing a synchronous AXI-Lite request.
module xdma_axi_c2h(
  input clock,
  input reset,
  input [`CONFIG_DIFFTEST_HOST_AXIS_WIDTH-1:0] axi_tdata,
  input axi_tlast,
  output axi_tready,
  input axi_tvalid
);

import "DPI-C" function void v_xdma_c2h_ready(
  input byte channel,
  output bit ready
);

import "DPI-C" function void v_xdma_c2h_write(
  input byte channel,
  input bit [`CONFIG_DIFFTEST_HOST_AXIS_WIDTH-1:0] axi_tdata,
  input bit axi_tlast
);

// Simulate random ready of tready and avoid blocking when host is not waiting
reg [63:0] ready_timer;
reg        host_ready;
reg        poll_ready;
assign axi_tready = !reset && ready_timer == 64'b0 && host_ready;
wire c2h_fire = axi_tvalid && axi_tready;
wire poll_next = c2h_fire ? !axi_tlast : (ready_timer <= 64'd1);

initial begin
  ready_timer = 64'h0;
  host_ready = 1'b0;
  poll_ready = 1'b0;
end

always @(posedge clock) begin
  if (reset) begin
    ready_timer <= 64'h0;
    host_ready <= 1'b0;
  end
  else begin
    if (c2h_fire) begin
      v_xdma_c2h_write(0, axi_tdata, axi_tlast);
      if (axi_tlast) begin
        ready_timer <= $urandom_range(20000, 30000);
      end
    end
    else if (ready_timer != 64'b0) begin
      ready_timer <= ready_timer - 1;
    end

    if (poll_next) begin
      v_xdma_c2h_ready(0, poll_ready);
      host_ready <= poll_ready;
    end
    else begin
      host_ready <= 1'b0;
    end
  end
end

endmodule
