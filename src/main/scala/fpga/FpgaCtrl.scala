/***************************************************************************************
 * Copyright (c) 2026-2027 Beijing Institute of Open Source Chip (BOSC)
 * Copyright (c) 2020-2027 Institute of Computing Technology, Chinese Academy of Sciences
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

package difftest.fpga

import chisel3._
import chisel3.experimental.{noPrefix, ExtModule, IntParam, RawParam}
import chisel3.util.HasExtModuleInline

/** External reference to shared `src/test/vsrc/common/DifftestClockGate.v`. */
class DifftestClockGate extends ExtModule {
  val CK = IO(Input(Clock()))
  val E = IO(Input(Bool()))
  val Q = IO(Output(Clock()))
}

object DifftestClockGate {
  def apply(ck: Clock, en: Bool, name: String): Clock = noPrefix {
    val gate = Module(new DifftestClockGate).suggestName(name)
    gate.CK := ck
    gate.E := en
    gate.Q
  }
}

/** FPGA-only CDC synchronizer with explicit `ASYNC_REG` attribute and power-on init, auto-emitted into RTL. */
class DifftestRstSync(syncStages: Int = 3, init: Boolean = false)
  extends ExtModule(Map("SYNC_STAGES" -> IntParam(syncStages), "INIT" -> RawParam(if (init) "1'b1" else "1'b0")))
  with HasExtModuleInline {
  require(syncStages >= 2, s"DifftestRstSync requires syncStages >= 2, got $syncStages")
  val clk = IO(Input(Clock()))
  val async_in = IO(Input(Bool()))
  val sync_out = IO(Output(Bool()))

  setInline(
    "DifftestRstSync.v",
    """module DifftestRstSync #(
      |    parameter integer SYNC_STAGES = 3,
      |    parameter [0:0]   INIT        = 1'b0
      |) (
      |    input  wire clk,
      |    input  wire async_in,
      |    output wire sync_out
      |);
      |  (* ASYNC_REG = "TRUE" *) reg [SYNC_STAGES-1:0] sreg = {SYNC_STAGES{INIT}};
      |  reg sreg_pipe = INIT;
      |  always @(posedge clk) begin
      |    sreg      <= {sreg[SYNC_STAGES-2:0], async_in};
      |    sreg_pipe <= sreg[SYNC_STAGES-1];
      |  end
      |  assign sync_out = sreg_pipe;
      |endmodule
      |""".stripMargin,
  )
}

object DifftestRstSync {
  def apply(clk: Clock, asyncIn: Bool, name: String): Bool = noPrefix {
    val sync = Module(new DifftestRstSync).suggestName(name)
    sync.clk := clk
    sync.async_in := asyncIn
    sync.sync_out
  }
}

/** FPGA DiffTest runtime control plane (clock gating, reset sync, host startup wait, C2H stream gating). */
class DifftestFpgaCtrl(startupWaitBits: Int = 20) extends RawModule {
  val io = IO(new Bundle {
    val boardCrg = new BoardCrgIO
    val hostClock = Input(Clock())
    val gatewayClockEnable = Input(Bool())
    val hostReset = Input(Bool())
    val diffEnable = Input(Bool())
    val rtcClock = Output(Clock())
    val cpuReset = Output(Bool())
    val toHostEnable = Output(Bool())
  })

  val sysRstn = io.boardCrg.sys_rstn_in && !io.hostReset
  val cpuRstn = io.boardCrg.soc_rstn_in && !io.hostReset
  // Keep gated clocks running while DiffTest is disabled or either reset is asserted.
  val socClkEn = io.gatewayClockEnable || !io.diffEnable || !sysRstn || !cpuRstn
  // Instance names `SOC_CLK_CTRL` and `RTC_CLK_CTRL` are matched by UVHS clock scripts.
  val socClk = DifftestClockGate(io.boardCrg.soc_clk_in, socClkEn, "SOC_CLK_CTRL")

  io.boardCrg.soc_clk_out := socClk
  io.boardCrg.soc_clk_en := socClkEn
  io.boardCrg.soc_rstn_out := DifftestRstSync(socClk, cpuRstn, "soc_rstn_sync")
  io.boardCrg.sys_rstn_out := sysRstn
  io.rtcClock := DifftestClockGate(io.boardCrg.rtc_clk, socClkEn, "RTC_CLK_CTRL")
  io.cpuReset := !cpuRstn

  val cpuRstnSync = DifftestRstSync(io.hostClock, cpuRstn, "cpu_rstn_host_sync")
  val diffEnableSync = DifftestRstSync(io.hostClock, io.diffEnable, "diff_enable_host_sync")
  val toHostReady = withClockAndReset(io.hostClock, !(cpuRstnSync && diffEnableSync)) {
    val waitCnt = RegInit(0.U(startupWaitBits.W))
    val ready = RegInit(false.B)
    when(waitCnt.andR) {
      ready := true.B
    }.otherwise {
      waitCnt := waitCnt + 1.U
    }
    ready
  }

  io.toHostEnable := cpuRstnSync && toHostReady
}
