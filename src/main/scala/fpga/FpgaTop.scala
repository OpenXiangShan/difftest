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
import chisel3.experimental.dataview._
import difftest.{DifftestFpgaIO, DifftestJTAGIO, DifftestModule, HasDiffTestInterfaces}
import difftest.common._
import difftest.gateway.Gateway

case class FpgaPortWidths(
  memAddrWidth: Int = 36,
  memIdWidth: Int = 14,
  periAddrWidth: Int = 31,
  periDataWidth: Int = 64,
  periIdWidth: Int = 2,
  dmaAddrWidth: Int = 36,
  dmaIdWidth: Int = 14,
  extIntrWidth: Int = 64,
)

/** Board clock & reset generator interface grouped by domain (flattened onto `FpgaTop` via `FlatIO`). */
class BoardCrgIO extends Bundle {
  // SoC/CPU clock domain (board clock -> optional DiffTest clock gate -> board DDR/bridge consumers)
  val soc_clk_in = Input(Clock())
  val soc_clk_out = Output(Clock())
  val soc_clk_en = Output(Bool())
  val rtc_clk = Input(Clock())

  // SoC/CPU reset (SW5 -> host-qualified; `soc_rstn_out` is synchronized to `soc_clk_out` for bridge reset)
  val soc_rstn_in = Input(Bool())
  val soc_rstn_out = Output(Bool())

  // System/peripheral reset (SW6 -> host-qualified async output for board CRG / JTAG reset)
  val sys_rstn_in = Input(Bool())
  val sys_rstn_out = Output(Bool())
}

class FpgaJTAGIO extends Bundle {
  val tck = Input(Clock())
  val tms = Input(Bool())
  val tdi = Input(Bool())
  val tdo_data = Output(Bool())
  val tdo_driven = Output(Bool())

  def connect(cpuJtag: DifftestJTAGIO, jtagReset: Bool): Unit = {
    cpuJtag.tck := tck
    cpuJtag.tms := tms
    cpuJtag.tdi := tdi
    tdo_data := cpuJtag.tdoData
    tdo_driven := cpuJtag.tdoDriven
    cpuJtag.reset := jtagReset.asTypeOf(cpuJtag.reset)
  }

  def tieOff(): Unit = {
    tdo_data := false.B
    tdo_driven := false.B
  }
}

class FpgaSocIO(val dmaDataWidth: Int, val widths: FpgaPortWidths = FpgaPortWidths()) extends Bundle {
  val peri = new VerilogAXI4Record(widths.periAddrWidth, widths.periDataWidth, widths.periIdWidth, 0)
  val dma = Flipped(new VerilogAXI4Record(widths.dmaAddrWidth, dmaDataWidth, widths.dmaIdWidth, 0))
  val ext_intrs = Input(UInt(widths.extIntrWidth.W))
  val jtag = new FpgaJTAGIO

  def connect(fpga: DifftestFpgaIO, jtagReset: Bool): Unit = {
    fpga.peri match {
      case Some(p) => AXI4Bundle.connectRecord(peri, p)
      case None    => AXI4Bundle.tieOffSlave(peri)
    }
    fpga.dma match {
      case Some(d) => AXI4Bundle.connectRecord(d, dma)
      case None    => AXI4Bundle.tieOffMaster(dma)
    }
    fpga.extIntrs.foreach { intrs =>
      val width = intrs.getWidth
      val extWidth = ext_intrs.getWidth
      intrs := (if (width <= extWidth) ext_intrs(width - 1, 0) else ext_intrs.pad(width))
    }
    fpga.jtag match {
      case Some(cpuJtag) => jtag.connect(cpuJtag, jtagReset)
      case None          => jtag.tieOff()
    }
  }
}

class FpgaDiffHostIO(axisWidth: Int = Gateway.hostAxisWidth) extends Bundle {
  val ref_clk = Input(Clock())
  val ref_rstn = Input(Bool())
  val host_clk = Input(Clock())
  val to_host_en = Output(Bool())
  val ila_trigger = Output(Bool())
  val to_host_axis = new VerilogAXI4StreamRecord(axisWidth)
  val from_host_axis = Flipped(new VerilogAXI4StreamRecord(axisWidth))
  val cfg_axilite = Flipped(new VerilogAXI4LiteRecord(32, 32))
}

/** Standardized FPGA board-facing top instantiating the CPU directly for both DiffTest and `NO_DIFF` builds. */
class FpgaTop[T <: RawModule with HasDiffTestInterfaces](
  cpuGen: => T,
  modPrefix: Option[String] = None,
  withDiffTest: Boolean = true,
  portWidths: FpgaPortWidths = FpgaPortWidths(),
) extends RawModule {
  override def desiredName: String = modPrefix.getOrElse("") + super.desiredName

  val boardCrg = FlatIO(new BoardCrgIO)
  val diff = Option.when(withDiffTest)(IO(new FpgaDiffHostIO).suggestName("diff"))

  private val socClk = Wire(Clock())
  private val socReset = Wire(Bool())
  val cpu = withClockAndReset(socClk, socReset)(Module(cpuGen))
  cpu.suggestName("cpu")
  cpu.dutClock := socClk
  cpu.dutReset := socReset.asTypeOf(cpu.dutReset)

  private val cpuName = cpu.resolvedCpuName
  private val fpgaCfg = cpu.difftestFpgaIO.getOrElse {
    throw new IllegalArgumentException(s"FpgaTop requires $cpuName to override difftestFpgaIO")
  }
  private val memIO = cpu.difftestMemIO.getOrElse {
    throw new IllegalArgumentException(s"FpgaTop requires $cpuName to provide difftestMemIO")
  }
  require(memIO.mem.isEmpty, s"FpgaTop requires $cpuName difftestMemIO.mem to be None")
  private val cpuMem = memIO.cpu
  private val memDataWidth = AXI4Bundle.typeOf(cpuMem).dataWidth
  private val dmaDataWidth = fpgaCfg.dma.map(AXI4Bundle.typeOf(_).dataWidth).getOrElse(memDataWidth)

  val mem = IO(new VerilogAXI4Record(portWidths.memAddrWidth, memDataWidth, portWidths.memIdWidth, 0))
  val soc = IO(new FpgaSocIO(dmaDataWidth, portWidths))

  soc.connect(fpgaCfg, !boardCrg.sys_rstn_out)
  diff match {
    case Some(diffIO) => connectDiffTest(diffIO)
    case None         => connectNoDiff()
  }
  fpgaCfg.tieOff()

  private def connectDiffTest(diffIO: FpgaDiffHostIO): Unit = {
    // `u_difftest_ctrl` and `difftest_{cfg,host,memCtrl}` instance names are matched by UVHS Tcl scripts.
    val ctrl = Module(new DifftestFpgaCtrl).suggestName("u_difftest_ctrl")
    ctrl.io.boardCrg <> boardCrg
    ctrl.io.hostClock := diffIO.host_clk
    diffIO.to_host_en := ctrl.io.toHostEnable

    socClk := ctrl.io.boardCrg.soc_clk_out
    socReset := ctrl.io.cpuReset
    fpgaCfg.rtcClock.foreach(_ := ctrl.io.rtcClock)

    val gateway = withClockAndReset(socClk, socReset)(DifftestModule.collect(cpuName))
    gateway.refClock.foreach(_ := diffIO.ref_clk)

    val hostCtrl = DifftestFpgaHost.connect(
      gateway = gateway,
      refClock = diffIO.ref_clk,
      refReset = !diffIO.ref_rstn,
      cpuClock = socClk,
      hostClock = diffIO.host_clk,
      toHostAxis = diffIO.to_host_axis.viewAs[AXI4Stream],
      fromHostAxis = diffIO.from_host_axis.viewAs[AXI4Stream],
      cfgAxilite = diffIO.cfg_axilite.viewAs[AXI4LiteBundle],
      cpuMemIO = Some(memIO),
      memBaseAddr = fpgaCfg.memBaseAddr,
      toHostEnable = ctrl.io.toHostEnable,
      onMemOut = AXI4Bundle.connectRecord(mem, _),
    )
    ctrl.io.hostReset := hostCtrl.reset
    ctrl.io.diffEnable := hostCtrl.diffEnable
    ctrl.io.gatewayClockEnable := gateway.clockEnable.getOrElse(true.B)
    diffIO.ila_trigger := hostCtrl.ilaTrigger
    require(DifftestWiring.isEmpty, s"pending wires left: ${DifftestWiring.getPending}")
  }

  private def connectNoDiff(): Unit = {
    boardCrg.soc_clk_out := boardCrg.soc_clk_in
    boardCrg.soc_clk_en := true.B
    boardCrg.sys_rstn_out := boardCrg.sys_rstn_in
    boardCrg.soc_rstn_out := DifftestRstSync(boardCrg.soc_clk_in, boardCrg.soc_rstn_in, "soc_rstn_sync")

    socClk := boardCrg.soc_clk_in
    socReset := !boardCrg.soc_rstn_in
    fpgaCfg.rtcClock.foreach(_ := boardCrg.rtc_clk)
    AXI4Bundle.connectRecord(mem, cpuMem)
  }
}
