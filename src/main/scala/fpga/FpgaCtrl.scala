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

/** Two-stage active-low asynchronous-assert, synchronous-deassert reset synchronizer, auto-emitted into RTL. */
class DifftestAsyncRstSync extends ExtModule with HasExtModuleInline {
  val clk = IO(Input(Clock()))
  val async_rstn = IO(Input(Bool()))
  val sync_rstn = IO(Output(Bool()))

  setInline(
    "DifftestAsyncRstSync.v",
    s"""module DifftestAsyncRstSync (
       |    input  wire clk,
       |    input  wire async_rstn,
       |    output wire sync_rstn
       |);
       |${DifftestAsyncRstSync.stages("", "async_rstn")}
       |  assign sync_rstn = rstn_sync_1;
       |endmodule
       |""".stripMargin,
  )
}

object DifftestAsyncRstSync {
  private[fpga] def stages(prefix: String, rstn: String): String =
    s"""  (* ASYNC_REG = "TRUE" *) reg ${prefix}rstn_sync_0 = 1'b0;
       |  (* ASYNC_REG = "TRUE" *) reg ${prefix}rstn_sync_1 = 1'b0;
       |  always @(posedge ${prefix}clk or negedge $rstn) begin
       |    if (!$rstn) begin
       |      ${prefix}rstn_sync_0 <= 1'b0;
       |      ${prefix}rstn_sync_1 <= 1'b0;
       |    end else begin
       |      ${prefix}rstn_sync_0 <= 1'b1;
       |      ${prefix}rstn_sync_1 <= ${prefix}rstn_sync_0;
       |    end
       |  end""".stripMargin

  def apply(clk: Clock, asyncRstn: Bool, name: String): Bool = noPrefix {
    val sync = Module(new DifftestAsyncRstSync).suggestName(name)
    sync.clk := clk
    sync.async_rstn := asyncRstn
    sync.sync_rstn
  }
}

/** Closed-loop pulse-preserving clock-enable CDC across asynchronous clock domains, auto-emitted into RTL. */
class DifftestClkEnCDC extends ExtModule with HasExtModuleInline {
  val src_clk = IO(Input(Clock()))
  val dst_clk = IO(Input(Clock()))
  val sys_rstn = IO(Input(Bool()))
  val src_en = IO(Input(Bool()))
  val dst_en = IO(Output(Bool()))

  setInline(
    "DifftestClkEnCDC.v",
    s"""module DifftestClkEnCDC (
       |    input  wire src_clk,
       |    input  wire dst_clk,
       |    input  wire sys_rstn,
       |    input  wire src_en,
       |    output wire dst_en
       |);
       |${DifftestClkEnCDC.resetSync}
       |
       |  reg src_en_hold;
       |  reg src_resume_pending;
       |  (* ASYNC_REG = "TRUE" *) reg [1:0] ack_sync;
       |  (* ASYNC_REG = "TRUE" *) reg [1:0] en_sync;
       |
       |  always @(posedge dst_clk or negedge dst_rstn) begin
       |    if (!dst_rstn) en_sync <= 2'b11;
       |    else en_sync <= {en_sync[0], src_en_hold};
       |  end
       |  assign dst_en = en_sync[1];
       |
       |  wire ack = ack_sync[1];
       |  always @(posedge src_clk or negedge src_rstn) begin
       |    if (!src_rstn) ack_sync <= 2'b11;
       |    else ack_sync <= {ack_sync[0], dst_en};
       |  end
       |
       |  // Hold each transition until acknowledged; remember a resume during a pending pause.
       |  always @(posedge src_clk or negedge src_rstn) begin
       |    if (!src_rstn) begin
       |      src_en_hold        <= 1'b1;
       |      src_resume_pending <= 1'b0;
       |    end else if (src_en_hold) begin
       |      if (ack && !src_en) src_en_hold <= 1'b0;
       |    end else if (!ack) begin
       |      if (src_en || src_resume_pending) begin
       |        src_en_hold        <= 1'b1;
       |        src_resume_pending <= 1'b0;
       |      end
       |    end else if (src_en) begin
       |      src_resume_pending <= 1'b1;
       |    end
       |  end
       |endmodule
       |""".stripMargin,
  )
}

object DifftestClkEnCDC {
  private[fpga] val resetSync = Seq("src", "dst").map { domain =>
    val stages = DifftestAsyncRstSync.stages(s"${domain}_", "sys_rstn")
    s"$stages\n  wire ${domain}_rstn = ${domain}_rstn_sync_1;"
  }.mkString("\n")

  def apply(srcClk: Clock, dstClk: Clock, sysRstn: Bool, srcEn: Bool, name: String): Bool = noPrefix {
    val cdc = Module(new DifftestClkEnCDC).suggestName(name)
    cdc.src_clk := srcClk
    cdc.dst_clk := dstClk
    cdc.sys_rstn := sysRstn
    cdc.src_en := srcEn
    cdc.dst_en
  }
}

/** Credit-based RTC clock-enable synchronizer maintaining exact CPU-to-RTC ratio across CDC. */
class DifftestRtcClkEnCDC extends ExtModule with HasExtModuleInline {
  val src_clk = IO(Input(Clock()))
  val dst_clk = IO(Input(Clock()))
  val sys_rstn = IO(Input(Bool()))
  val src_en = IO(Input(Bool()))
  val bypass = IO(Input(Bool()))
  val dst_en = IO(Output(Bool()))

  setInline(
    "DifftestRtcClkEnCDC.v",
    s"""`ifndef DIFFTEST_RTC_CLK_RATIO
       |`define DIFFTEST_RTC_CLK_RATIO 50
       |`endif
       |module DifftestRtcClkEnCDC #(
       |    parameter integer RATIO = `DIFFTEST_RTC_CLK_RATIO
       |) (
       |    input  wire src_clk,
       |    input  wire dst_clk,
       |    input  wire sys_rstn,
       |    input  wire src_en,
       |    input  wire bypass,
       |    output wire dst_en
       |);
       |  localparam integer CRED_W = 4;
       |  localparam [CRED_W-1:0] CRED_MAX_INFLIGHT = 4'd15;
       |
       |  function [CRED_W-1:0] bin2gray(input [CRED_W-1:0] b);
       |    bin2gray = b ^ (b >> 1);
       |  endfunction
       |
       |  function [CRED_W-1:0] gray2bin(input [CRED_W-1:0] g);
       |    gray2bin = {g[3], ^g[3:2], ^g[3:1], ^g[3:0]};
       |  endfunction
       |
       |${DifftestClkEnCDC.resetSync}
       |
       |  wire run = !bypass && src_en;
       |  wire earn_tick;
       |  generate
       |    if (RATIO > 1) begin : gen_div
       |      localparam integer CNT_W = $$clog2(RATIO);
       |      localparam integer CNT_MAX = RATIO - 1;
       |      reg [CNT_W-1:0] run_cnt;
       |      wire at_max = run_cnt == CNT_MAX[CNT_W-1:0];
       |      always @(posedge src_clk or negedge src_rstn) begin
       |        if (!src_rstn) run_cnt <= {CNT_W{1'b0}};
       |        else if (run) begin
       |          if (at_max) run_cnt <= {CNT_W{1'b0}};
       |          else run_cnt <= run_cnt + 1'b1;
       |        end
       |      end
       |      assign earn_tick = run && at_max;
       |    end else begin : gen_pass
       |      assign earn_tick = run;
       |    end
       |  endgenerate
       |
       |  reg [CRED_W-1:0] src_cred_bin;
       |  (* keep = "true" *) reg [CRED_W-1:0] src_cred_gray;
       |  reg [CRED_W-1:0] dst_cred_bin;
       |  (* keep = "true" *) reg [CRED_W-1:0] dst_cred_gray;
       |  reg              src_bypass_reg;
       |
       |  (* ASYNC_REG = "TRUE" *) reg [CRED_W-1:0] dst_cred_gray_sync_0;
       |  (* ASYNC_REG = "TRUE" *) reg [CRED_W-1:0] dst_cred_gray_sync_1;
       |  (* ASYNC_REG = "TRUE" *) reg [CRED_W-1:0] src_cred_gray_sync_0;
       |  (* ASYNC_REG = "TRUE" *) reg [CRED_W-1:0] src_cred_gray_sync_1;
       |  (* ASYNC_REG = "TRUE" *) reg bypass_sync_0;
       |  (* ASYNC_REG = "TRUE" *) reg bypass_sync_1;
       |  reg dst_en_reg;
       |
       |  wire [CRED_W-1:0] cred_in_flight = src_cred_bin - gray2bin(dst_cred_gray_sync_1);
       |  wire [CRED_W-1:0] src_cred_bin_next = src_cred_bin + 4'd1;
       |  always @(posedge src_clk or negedge src_rstn) begin
       |    if (!src_rstn) begin
       |      dst_cred_gray_sync_0 <= {CRED_W{1'b0}};
       |      dst_cred_gray_sync_1 <= {CRED_W{1'b0}};
       |      src_bypass_reg       <= 1'b1;
       |      src_cred_bin         <= {CRED_W{1'b0}};
       |      src_cred_gray        <= {CRED_W{1'b0}};
       |    end else begin
       |      dst_cred_gray_sync_0 <= dst_cred_gray;
       |      dst_cred_gray_sync_1 <= dst_cred_gray_sync_0;
       |      src_bypass_reg       <= bypass;
       |      if (earn_tick && (cred_in_flight != CRED_MAX_INFLIGHT)) begin
       |        src_cred_bin  <= src_cred_bin_next;
       |        src_cred_gray <= bin2gray(src_cred_bin_next);
       |      end
       |    end
       |  end
       |
       |  wire cred_avail = (src_cred_gray_sync_1 != dst_cred_gray);
       |  wire [CRED_W-1:0] dst_cred_bin_next = dst_cred_bin + 4'd1;
       |  always @(posedge dst_clk or negedge dst_rstn) begin
       |    if (!dst_rstn) begin
       |      src_cred_gray_sync_0 <= {CRED_W{1'b0}};
       |      src_cred_gray_sync_1 <= {CRED_W{1'b0}};
       |      bypass_sync_0        <= 1'b1;
       |      bypass_sync_1        <= 1'b1;
       |      dst_cred_bin         <= {CRED_W{1'b0}};
       |      dst_cred_gray        <= {CRED_W{1'b0}};
       |      dst_en_reg           <= 1'b1;
       |    end else begin
       |      src_cred_gray_sync_0 <= src_cred_gray;
       |      src_cred_gray_sync_1 <= src_cred_gray_sync_0;
       |      bypass_sync_0        <= src_bypass_reg;
       |      bypass_sync_1        <= bypass_sync_0;
       |      if (cred_avail) begin
       |        dst_cred_bin  <= dst_cred_bin_next;
       |        dst_cred_gray <= bin2gray(dst_cred_bin_next);
       |      end
       |      dst_en_reg <= bypass_sync_1 || cred_avail;
       |    end
       |  end
       |  assign dst_en = dst_en_reg;
       |endmodule
       |""".stripMargin,
  )
}

object DifftestRtcClkEnCDC {
  def apply(srcClk: Clock, dstClk: Clock, sysRstn: Bool, srcEn: Bool, bypass: Bool, name: String): Bool = noPrefix {
    val cdc = Module(new DifftestRtcClkEnCDC).suggestName(name)
    cdc.src_clk := srcClk
    cdc.dst_clk := dstClk
    cdc.sys_rstn := sysRstn
    cdc.src_en := srcEn
    cdc.bypass := bypass
    cdc.dst_en
  }
}

/** FPGA DiffTest runtime control plane (clock gating, reset sync, host startup wait, C2H stream gating). */
class DifftestFpgaCtrl(startupWaitBits: Int = 20, hasAsyncSoc: Boolean = false) extends RawModule {
  val io = IO(new Bundle {
    val boardCrg = new BoardCrgIO(hasAsyncSoc)
    val refClock = Input(Clock())
    val refRstn = Input(Bool())
    val hostClock = Input(Clock())
    val gatewayClockEnable = Input(Bool())
    val hostReset = Input(Bool())
    val diffEnable = Input(Bool())
    val refReset = Output(Bool())
    val rtcClock = Output(Clock())
    val cpuReset = Output(Bool())
    val toHostEnable = Output(Bool())
  })

  // Synchronize board ref_rstn into refClock with async-assert, sync-deassert semantics
  // so downstream async-reset flops in DifftestFpgaHost release cleanly without recovery races.
  io.refReset := !DifftestAsyncRstSync(io.refClock, io.refRstn, "u_difftest_ref_rstn_sync")

  val sysRstn = io.boardCrg.sys_rstn_in && !io.hostReset
  val cpuRstn = io.boardCrg.soc_rstn_in && !io.hostReset
  val (effectiveSysRstn, effectiveCpuRstn) = if (hasAsyncSoc) {
    // Synchronize board resets into refClock with async-assert, sync-deassert semantics
    // so short external reset pulses assert coherently across both DUT and LLC bridge.
    val sysSync = DifftestAsyncRstSync(io.refClock, io.boardCrg.sys_rstn_in, "difftest_sys_rstn_sync")
    val cpuSync = DifftestAsyncRstSync(io.refClock, io.boardCrg.soc_rstn_in, "difftest_cpu_rstn_sync")
    (sysSync && !io.hostReset, cpuSync && !io.hostReset)
  } else {
    (sysRstn, cpuRstn)
  }
  // Keep gated clocks running while DiffTest is disabled or either reset is asserted.
  val socClkEn = io.gatewayClockEnable || !io.diffEnable || !effectiveSysRstn || !effectiveCpuRstn
  // Instance names `SOC_CLK_CTRL`, `LLC_CLK_CTRL`, and `RTC_CLK_CTRL` are matched by UVHS clock scripts.
  val socClk = DifftestClockGate(io.boardCrg.soc_clk_in, socClkEn, "SOC_CLK_CTRL")

  io.boardCrg.soc_clk_out := socClk
  io.boardCrg.soc_clk_en := socClkEn
  io.boardCrg.soc_rstn_out := DifftestRstSync(socClk, effectiveCpuRstn, "soc_rstn_sync")
  io.boardCrg.sys_rstn_out := sysRstn

  val rtcClkEn = if (hasAsyncSoc) {
    val asyncClkIn = io.boardCrg.soc_async_clk_in.get
    val llcClkEn = DifftestClkEnCDC(io.refClock, asyncClkIn, io.boardCrg.sys_rstn_in, socClkEn, "llc_gate_enable_sync")
    io.boardCrg.soc_async_clk_out.get := DifftestClockGate(asyncClkIn, llcClkEn, "LLC_CLK_CTRL")
    io.boardCrg.soc_async_clk_en.get := llcClkEn
    val rtcBypass = !effectiveSysRstn || !effectiveCpuRstn
    DifftestRtcClkEnCDC(
      io.refClock,
      io.boardCrg.rtc_clk,
      io.boardCrg.sys_rstn_in,
      socClkEn,
      rtcBypass,
      "rtc_gate_enable_sync",
    )
  } else {
    socClkEn
  }
  io.rtcClock := DifftestClockGate(io.boardCrg.rtc_clk, rtcClkEn, "RTC_CLK_CTRL")
  io.cpuReset := !effectiveCpuRstn

  val cpuRstnSync = DifftestRstSync(io.hostClock, effectiveCpuRstn, "cpu_rstn_host_sync")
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
