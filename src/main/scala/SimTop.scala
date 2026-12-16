/***************************************************************************************
 * Copyright (c) 2020-2025 Institute of Computing Technology, Chinese Academy of Sciences
 * Copyright (c) 2025 Beijing Institute of Open Source Chip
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
import difftest.common.{
  AXI4Bundle,
  AXI4LiteBundle,
  AXI4Stream,
  DifftestWiring,
  VerilogAXI4LiteRecord,
  VerilogAXI4Record,
  VerilogAXI4StreamRecord,
}
import difftest.fpga.{DifftestMemCtrl, HostEndpoint, StableUIntCDC, XDMAConfigBar, XDMAHostCtrlIO}
import difftest.gateway.Gateway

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

trait HasDiffTestInterfaces extends ImplicitClock with ImplicitReset { this: RawModule =>
  def cpuName: Option[String] = None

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
}

// Top-level module for DiffTest simulation. Will be created by DifftestModule.top
class SimTop[T <: RawModule with HasDiffTestInterfaces](cpuGen: => T, modPrefix: Option[String]) extends Module {
  override def desiredName: String = modPrefix.getOrElse("") + super.desiredName
  val cpu = Module(cpuGen)
  cpu.dutClock := clock

  val cpuName = cpu.cpuName.getOrElse(cpu.getClass.getName.split("\\.").last)
  val fpgaHostReset = WireInit(false.B)
  val fpgaDiffEnable = WireInit(true.B)
  val gateway = withReset(reset.asBool || fpgaHostReset) {
    DifftestModule.collect(cpuName)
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
    gateway.fpgaIO.foreach { fpgaIO =>
      val ref_reset = IO(Input(Bool()))
      val cfgResetReq = WireInit(false.B)
      val cfgResetActive = withClockAndReset(ref_clock.get, ref_reset.asAsyncReset) {
        val cnt = RegInit(0.U(4.W))
        val active = RegInit(true.B)
        when(cfgResetReq && cnt === 0.U) {
          cnt := 10.U
          active := true.B
        }.elsewhen(cnt =/= 0.U) {
          cnt := cnt - 1.U
          active := cnt =/= 1.U
        }.otherwise {
          active := false.B
        }
        active
      }
      withClockAndReset(ref_clock.get, cfgResetActive) {
        val cfg = Module(new XDMAConfigBar)
        cfgResetReq := cfg.io.cfgReset
        val ctrl = cfg.io.hostCtrl
        val host = Module(new HostEndpoint(fpgaIO.bits.getWidth, Gateway.hostAxisWidth))

        host.io.difftest.valid := fpgaIO.valid && ctrl.diffEnable
        host.io.difftest.bits := fpgaIO.bits
        fpgaIO.ready := Mux(ctrl.diffEnable, host.io.difftest.ready, true.B)
        val pcie_clock = IO(Input(Clock()))
        host.io.pcie_clock := pcie_clock

        val toHost = host.io.to_host_axis
        val to_host_axis = IO(VerilogAXI4StreamRecord.typeOf(toHost))
        to_host_axis.viewAs[AXI4Stream] <> toHost

        val from_host_axis = IO(Flipped(new VerilogAXI4StreamRecord(Gateway.hostAxisWidth)))

        val cfg_axilite = IO(Flipped(new VerilogAXI4LiteRecord(32, 32)))
        cfg.io.axilite <> cfg_axilite.viewAs[AXI4LiteBundle]

        val hostCtrl = IO(Output(new XDMAHostCtrlIO))
        hostCtrl := ctrl
        fpgaHostReset := ctrl.reset
        fpgaDiffEnable := ctrl.diffEnable
        gateway.fpgaSquashEnable.foreach(_ := ctrl.enableSquash)
        gateway.fpgaSquashMaxFused.foreach(_ := ctrl.squashMaxFused)
        gateway.fpgaIlaBase.foreach(_ := cfg.io.ilaBase)
        gateway.fpgaIlaSize.foreach(_ := Mux(ctrl.diffEnable, cfg.io.ilaSize, 0.U))

        val hostMem = cfg.io.memCtrl
        hostMem.memInitStatus := 0.U
        hostMem.memH2CStatus := 0.U
        from_host_axis.viewAs[AXI4Stream].ready := false.B
        cpu.difftestMemIO.foreach { case DifftestMemIO(cpuRecord, memRecord, socClock) =>
          val cpuAxi = Wire(AXI4Bundle.typeOf(cpuRecord))
          AXI4Bundle.connectRecord(cpuAxi, cpuRecord)
          val memClock = socClock.getOrElse(ref_clock.get)
          val memReset = socClock.map { llcClock =>
            withClockAndReset(llcClock, cfgResetActive.asAsyncReset) {
              val memResetSync_0 = RegInit(true.B)
              val memResetSync_1 = RegInit(true.B)
              val memResetSync_2 = RegInit(true.B)
              memResetSync_0 := false.B
              memResetSync_1 := memResetSync_0
              memResetSync_2 := memResetSync_1
              memResetSync_2
            }
          }.getOrElse(cfgResetActive)
          val memCtrl = withClockAndReset(memClock, memReset) {
            Module(
              new DifftestMemCtrl(
                cpuAxi.cloneType,
                Gateway.hostAxisWidth,
                baseAddr = 0x80000000L,
                splitClock = socClock.isDefined,
              )
            )
          }
          val mem = memCtrl.io.ctrl
          socClock match {
            case Some(llcClock) =>
              val memInitPrev = RegNext(hostMem.memInit, false.B)
              val memInitEpochReg = RegInit(false.B)
              val memInitEpoch = Mux(hostMem.memInit && !memInitPrev, ~memInitEpochReg, memInitEpochReg)
              memInitEpochReg := memInitEpoch

              val memH2CPrev = RegNext(hostMem.memH2C, false.B)
              val memH2CEpochReg = RegInit(false.B)
              val memH2CEpoch = Mux(hostMem.memH2C && !memH2CPrev, ~memH2CEpochReg, memH2CEpochReg)
              memH2CEpochReg := memH2CEpoch

              val cmdIn = Wire(new Bundle {
                val memInit = Bool()
                val memInitEpoch = Bool()
                val memH2C = Bool()
                val memH2CEpoch = Bool()
                val memCPU = Bool()
                val seed = UInt(32.W)
                val ramSizeMB = UInt(32.W)
                val h2cSizeMB = UInt(32.W)
                val cpuAXIDelay = UInt(32.W)
              })
              cmdIn.memInit := hostMem.memInit
              cmdIn.memInitEpoch := memInitEpoch
              cmdIn.memH2C := hostMem.memH2C
              cmdIn.memH2CEpoch := memH2CEpoch
              cmdIn.memCPU := hostMem.memCPU
              cmdIn.seed := hostMem.seed
              cmdIn.ramSizeMB := hostMem.ramSizeMB
              cmdIn.h2cSizeMB := hostMem.h2cSizeMB
              cmdIn.cpuAXIDelay := hostMem.cpuAXIDelay
              val commandCDC = Module(new StableUIntCDC(cmdIn.getWidth, splitReset = true))
              commandCDC.io.destinationClock := llcClock
              commandCDC.io.destinationReset.get := memReset.asAsyncReset
              commandCDC.io.in := cmdIn.asUInt
              val cmdOut = commandCDC.io.out.asTypeOf(chiselTypeOf(cmdIn))
              mem.memCPU := cmdOut.memCPU
              mem.seed := cmdOut.seed
              mem.ramSizeMB := cmdOut.ramSizeMB
              mem.h2cSizeMB := cmdOut.h2cSizeMB
              mem.cpuAXIDelay := cmdOut.cpuAXIDelay

              val (initDoneEpoch, initDoneStatus, h2cDoneEpoch, h2cDoneStatus) =
                withClockAndReset(llcClock, memReset) {
                  val iDoneEpoch = RegInit(false.B)
                  val iDoneStatus = RegInit(0.U(2.W))
                  val iCooling = RegInit(false.B)
                  val iActive = cmdOut.memInit && (cmdOut.memInitEpoch =/= iDoneEpoch) && !iCooling
                  mem.memInit := iActive
                  when(iCooling) {
                    iCooling := false.B
                  }.elsewhen(iActive && mem.memInitStatus =/= 0.U) {
                    iDoneEpoch := cmdOut.memInitEpoch
                    iDoneStatus := mem.memInitStatus
                    iCooling := true.B
                  }

                  val hDoneEpoch = RegInit(false.B)
                  val hDoneStatus = RegInit(0.U(2.W))
                  val hCooling = RegInit(false.B)
                  val hActive = cmdOut.memH2C && (cmdOut.memH2CEpoch =/= hDoneEpoch) && !hCooling
                  mem.memH2C := hActive
                  when(hCooling) {
                    hCooling := false.B
                  }.elsewhen(hActive && mem.memH2CStatus =/= 0.U) {
                    hDoneEpoch := cmdOut.memH2CEpoch
                    hDoneStatus := mem.memH2CStatus
                    hCooling := true.B
                  }

                  (iDoneEpoch, iDoneStatus, hDoneEpoch, hDoneStatus)
                }

              val statusCDC = withClockAndReset(llcClock, memReset) {
                Module(new StableUIntCDC(6, splitReset = true))
              }
              statusCDC.io.destinationClock := ref_clock.get
              statusCDC.io.destinationReset.get := cfgResetActive.asAsyncReset
              statusCDC.io.in := initDoneEpoch ## initDoneStatus ## h2cDoneEpoch ## h2cDoneStatus
              hostMem.memInitStatus := Mux(statusCDC.io.out(5) === memInitEpoch, statusCDC.io.out(4, 3), 0.U)
              hostMem.memH2CStatus := Mux(statusCDC.io.out(2) === memH2CEpoch, statusCDC.io.out(1, 0), 0.U)
            case None =>
              mem <> hostMem
          }
          memCtrl.io.cpu_clock := socClock.getOrElse(clock)
          memCtrl.io.pcie_clock := pcie_clock
          memCtrl.io.h2c <> from_host_axis.viewAs[AXI4Stream]
          memCtrl.io.cpu <> cpuAxi
          memRecord match {
            case Some(record) =>
              AXI4Bundle.connectRecord(record, memCtrl.io.mem)
            case None =>
              val mem = IO(VerilogAXI4Record.typeOf(cpuAxi))
              mem.viewAs[AXI4Bundle] <> memCtrl.io.mem
          }
        }
      }
    }

    gateway.clockEnable.foreach { clockEnable =>
      val clock_enable = IO(Output(Bool()))
      clock_enable := clockEnable || fpgaHostReset || !fpgaDiffEnable
    }
  }

  cpu.dutReset := (reset.asBool || fpgaHostReset).asTypeOf(cpu.dutReset)
  cpu.connectTopIOs(difftest)
  cpu.dutIOs.foreach { case (name, gen) =>
    val io = IO(chiselTypeOf(gen)).suggestName(name)
    dontTouch(gen)
    io <> gen
  }

  // There should not be anymore IOs
  require(DifftestWiring.isEmpty, s"pending wires left: ${DifftestWiring.getPending}")
}
