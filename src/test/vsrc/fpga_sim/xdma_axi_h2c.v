/***************************************************************************************
* Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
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

// XDMA H2C AXI-Stream software model.
// Poll the shared-memory queue synchronously on the simulator clock edge so
// payload updates never race with Verilator/VCS evaluation.
module xdma_axi_h2c(
  input clock,
  input reset,
  output reg [`CONFIG_DIFFTEST_HOST_AXIS_WIDTH-1:0] axi_tdata,
  output reg [`CONFIG_DIFFTEST_HOST_AXIS_BYTES-1:0] axi_tkeep,
  output reg axi_tlast,
  input axi_tready,
  output reg axi_tvalid
);

import "DPI-C" function void v_xdma_h2c_poll(
  output bit [`CONFIG_DIFFTEST_HOST_AXIS_WIDTH-1:0] data,
  output longint unsigned keep,
  output bit last,
  output bit valid
);

reg [`CONFIG_DIFFTEST_HOST_AXIS_WIDTH-1:0] poll_data;
/* verilator lint_off UNUSED */
reg [63:0] poll_keep;
/* verilator lint_on UNUSED */
reg        poll_last;
reg        poll_valid;

initial begin
  axi_tdata = `CONFIG_DIFFTEST_HOST_AXIS_WIDTH'b0;
  axi_tkeep = `CONFIG_DIFFTEST_HOST_AXIS_BYTES'b0;
  axi_tlast = 1'b0;
  axi_tvalid = 1'b0;
  poll_data = `CONFIG_DIFFTEST_HOST_AXIS_WIDTH'b0;
  poll_keep = 64'b0;
  poll_last = 1'b0;
  poll_valid = 1'b0;
end

always @(posedge clock) begin
  if (reset) begin
    axi_tdata <= `CONFIG_DIFFTEST_HOST_AXIS_WIDTH'b0;
    axi_tkeep <= `CONFIG_DIFFTEST_HOST_AXIS_BYTES'b0;
    axi_tlast <= 1'b0;
    axi_tvalid <= 1'b0;
  end
  else if (!axi_tvalid || axi_tready) begin
    v_xdma_h2c_poll(poll_data, poll_keep, poll_last, poll_valid);
    if (poll_valid) begin
      axi_tdata <= poll_data;
      axi_tkeep <= poll_keep[`CONFIG_DIFFTEST_HOST_AXIS_BYTES-1:0];
      axi_tlast <= poll_last;
      axi_tvalid <= 1'b1;
    end
    else begin
      axi_tvalid <= 1'b0;
    end
  end
end

endmodule
