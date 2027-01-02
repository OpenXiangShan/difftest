/***************************************************************************************
 * Copyright (c) 2020-2027 Institute of Computing Technology, Chinese Academy of Sciences
 * Copyright (c) 2025-2027 Beijing Institute of Open Source Chip (BOSC)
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

package difftest

import chisel3._
import chisel3.experimental.prefix
import chisel3.experimental.dataview._
import chisel3.reflect.DataMirror
import difftest.common._
import difftest.fpga.{DifftestFpgaHost, HostCtrlIO}
import difftest.gateway.{Gateway, GatewayResult}

class DifftestTopIO extends Bundle {
  val exit = Output(UInt(64.W))
  val step = Output(UInt(64.W))
  val perfCtrl = new PerfCtrlIO
  val logCtrl = new LogCtrlIO
  val uart = new UARTIO
}

class PerfCtrlIO extends Bundle {
  val clean = Input(Bool())
  val dump = Input(Bool())
}

class LogCtrlIO extends Bundle {
  val begin = Input(UInt(64.W))
  val end = Input(UInt(64.W))
  val level = Input(UInt(64.W))

  def enable(timer: UInt): Bool = {
    val en = WireInit(false.B)
    en := timer >= begin && timer < end
    en
  }
}

// UART IO: input/output through the simulation framework
class UARTIO extends Bundle {
  val out = new Bundle {
    val valid = Output(Bool())
    val ch = Output(UInt(8.W))
  }
  val in = new Bundle {
    val valid = Output(Bool())
    val ch = Input(UInt(8.W))
  }
}

case class DifftestMemIO(cpu: Record, mem: Option[Record] = None, socClock: Option[Clock] = None)

case class DifftestJTAGIO(tck: Clock, tms: Bool, tdi: Bool, tdoData: Bool, tdoDriven: Bool, reset: Reset)

case class DifftestFpgaIO(
  peri: Option[Record] = None,
  dma: Option[Record] = None,
  extIntrs: Option[UInt] = None,
  rtcClock: Option[Clock] = None,
  jtag: Option[DifftestJTAGIO] = None,
  memBaseAddr: BigInt = 0x80000000L,
  tieOff: () => Unit = () => {},
)

trait HasDiffTestInterfaces extends ImplicitClock with ImplicitReset { this: RawModule =>
  def cpuName: Option[String] = None
  private[difftest] def resolvedCpuName: String = cpuName.getOrElse(getClass.getName.split("\\.").last)

  private[difftest] def dutClock = implicitClock
  private[difftest] def dutReset = implicitReset
  private[difftest] def dutIOs: Seq[(String, Data)] = {
    val memPorts = difftestMemIO.toSeq.flatMap { memIO =>
      memIO.cpu +: memIO.mem.toSeq
    }
    def memPortFilter(data: Data): Boolean = memPorts.contains(data) && DifftestModule.isFPGA
    def portFilter(port: (String, Data)): Boolean = {
      memPortFilter(port._2) ||
      port._1.contains("bore") || // Internal port created by BoringUtils, connected to difftest only
      (port._2 match {
        case u: UARTIO => true // UART port for simulation framework, connected to difftest only
        case b: Bundle => b.elements.toSeq.exists(portFilter)
        case other     => Seq(dutClock, dutReset).contains(other)
      })
    }
    def portCollect(ports: Seq[(String, Data)]): Seq[(String, Data)] = {
      ports.filterNot(portFilter) ++
        ports.filter(portFilter).flatMap { case (root, data) =>
          if (memPortFilter(data)) {
            Seq.empty
          } else
            data match {
              case u: UARTIO => Seq.empty
              case b: Bundle => portCollect(b.elements.toSeq.map { case (n, d) => (s"${root}_${n}", d) })
              case _         => Seq.empty
            }
        }
    }
    portCollect(DataMirror.modulePorts(this))
  }

  def connectTopIOs(difftest: DifftestTopIO): Unit = {}
  def difftestMemIO: Option[DifftestMemIO] = None
  def difftestFpgaIO: Option[DifftestFpgaIO] = None
}

// Top-level module for DiffTest simulation. Will be created by DifftestModule.top
class SimTop[T <: RawModule with HasDiffTestInterfaces](cpuGen: => T, modPrefix: Option[String]) extends Module {
  override def desiredName: String = modPrefix.getOrElse("") + super.desiredName
  val cpu = Module(cpuGen)
  cpu.dutClock := clock

  val cpuName = cpu.resolvedCpuName
  val fpgaHostReset = WireInit(false.B)
  val fpgaDiffEnable = WireInit(true.B)
  val gateway = withReset(reset.asBool || fpgaHostReset) {
    Gateway.collect()
  }

  // IO: difftest_*
  val difftest = IO(new DifftestTopIO)

  difftest.exit := gateway.exit.getOrElse(0.U)
  difftest.step := gateway.step.getOrElse(0.U)
  difftest.uart := DontCare

  prefix("difftest") {
    // Required signals for LogPerfControl
    val timer = RegInit(0.U(64.W))
    timer := timer + 1.U
    dontTouch(timer)

    val log_enable = difftest.logCtrl.enable(timer)
    dontTouch(log_enable)

    val ref_clock = Option.when(gateway.refClock.isDefined)(IO(Input(Clock())))
    gateway.refClock.foreach(_ := ref_clock.get)

    // IO: difftest_fpga_*
    gateway.fpgaIO.foreach { _ =>
      val ref_reset = IO(Input(Bool()))
      val host_clock = IO(Input(Clock()))
      val to_host_axis = IO(new VerilogAXI4StreamRecord(Gateway.hostAxisWidth))
      val from_host_axis = IO(Flipped(new VerilogAXI4StreamRecord(Gateway.hostAxisWidth)))
      val cfg_axilite = IO(Flipped(new VerilogAXI4LiteRecord(32, 32)))
      val hostCtrl = IO(Output(new HostCtrlIO))
      hostCtrl := DifftestFpgaHost.connect(
        gateway = gateway,
        refClock = ref_clock.get,
        refReset = ref_reset,
        cpuClock = clock,
        hostClock = host_clock,
        toHostAxis = to_host_axis.viewAs[AXI4Stream],
        fromHostAxis = from_host_axis.viewAs[AXI4Stream],
        cfgAxilite = cfg_axilite.viewAs[AXI4LiteBundle],
        cpuMemIO = cpu.difftestMemIO,
        onMemOut = memOut => {
          val mem = IO(VerilogAXI4Record.typeOf(memOut))
          mem.viewAs[AXI4Bundle] <> memOut
        },
      )
      fpgaHostReset := hostCtrl.reset
      fpgaDiffEnable := hostCtrl.diffEnable
    }

    gateway.clockEnable.foreach { clockEnable =>
      val clock_enable = IO(Output(Bool()))
      clock_enable := clockEnable || fpgaHostReset || !fpgaDiffEnable
    }
  }

  cpu.dutReset := (reset.asBool || fpgaHostReset).asTypeOf(cpu.dutReset)
  cpu.connectTopIOs(difftest)
  val cpuDutIOs = cpu.dutIOs
  val hasSocAsyncClock = cpuDutIOs.exists { case (name, data) => name == "socAsyncClock" && data.isInstanceOf[Clock] }
  val socAsyncMacros = Option.when(hasSocAsyncClock)("CONFIG_HAS_SOC_ASYNC_CLOCK 1").toSeq
  DifftestModule.emitFiles(cpuName, gateway + GatewayResult(cppMacros = socAsyncMacros, vMacros = socAsyncMacros))
  cpuDutIOs.foreach { case (name, gen) =>
    val io = IO(chiselTypeOf(gen)).suggestName(name)
    dontTouch(gen)
    io <> gen
  }

  // There should not be anymore IOs
  require(DifftestWiring.isEmpty, s"pending wires left: ${DifftestWiring.getPending}")
}
