/***************************************************************************************
 * Copyright (c) 2025-2026 Beijing Institute of Open Source Chip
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

package difftest.fpga

import chisel3._
import chisel3.util._
import difftest.common.AXI4LiteBundle

/** Host Config BAR for both FPGA/FPGA_SIM
  *
  * Register Map:
  *   - 0x00: HOST_IO_CFG_RESET
  *   - 0x04: HOST_IO_RESET
  *   - 0x08: HOST_IO_DIFF_ENABLE
  *   - 0x0c: HOST_IO_ILA_TRIGGER
  *   - 0x10: HOST_IO_SQUASH_ENABLE
  *   - 0x14: HOST_IO_SQUASH_MAX_FUSED
  *   - 0x18: HOST_IO_SEED
  *   - 0x1c: HOST_IO_RAM_SIZE_MB
  *   - 0x20: HOST_IO_MEM_INIT
  *   - 0x24: HOST_IO_MEM_CPU
  *   - 0x28: HOST_IO_MEM_H2C
  *   - 0x2c: HOST_IO_H2C_SIZE_MB
  *   - 0x30: HOST_IO_CPU_AXI_DELAY
  *   - 0x34: HOST_IO_ILA_BASE_LO
  *   - 0x38: HOST_IO_ILA_BASE_HI
  *   - 0x3c: HOST_IO_ILA_SIZE
  */
class HostCtrlIO extends Bundle {
  val reset = Bool()
  val diffEnable = Bool()
  val ilaTrigger = Bool()
  val enableSquash = Bool()
  val squashMaxFused = UInt(8.W)
}

class HostMemCtrlIO extends Bundle {
  val memInit = Output(Bool())
  val memH2C = Output(Bool())
  val memCPU = Output(Bool())
  val seed = Output(UInt(32.W))
  val ramSizeMB = Output(UInt(32.W))
  val h2cSizeMB = Output(UInt(32.W))
  val cpuAXIDelay = Output(UInt(32.W))
  val memInitStatus = Input(UInt(2.W))
  val memH2CStatus = Input(UInt(2.W))
}

private object HostConfigReg extends Enumeration {
  val CfgReset, HostReset, DiffEnable, IlaTrigger, EnableSquash, SquashMaxFused, Seed, RamSizeMB, MemInit, MemCPU,
    MemH2C, H2CSizeMB, CpuAXIDelay, IlaBaseLo, IlaBaseHi, IlaSize = Value
}

class HostConfigBar(val addrWidth: Int = 32, val dataWidth: Int = 32) extends Module {
  require(dataWidth == 32, "HostConfigBar currently models a 32-bit AXI-Lite BAR")

  val io = IO(new Bundle {
    val axilite = Flipped(new AXI4LiteBundle(addrWidth, dataWidth))
    val cfgReset = Output(Bool())
    val hostCtrl = Output(new HostCtrlIO)
    val memCtrl = new HostMemCtrlIO
    val ilaBase = Output(UInt(64.W))
    val ilaSize = Output(UInt(32.W))
  })

  private val numRegs = HostConfigReg.maxId
  private val idxBits = log2Ceil(numRegs)
  private val regfile = RegInit(VecInit(Seq.tabulate(numRegs) { idx =>
    val init = if (idx == HostConfigReg.SquashMaxFused.id) 255 else 0
    init.U(dataWidth.W)
  }))

  private val ilaBase = RegInit(0.U(64.W))
  io.ilaBase := ilaBase
  io.ilaSize := regfile(HostConfigReg.IlaSize.id)

  io.hostCtrl.reset := regfile(HostConfigReg.HostReset.id)(0)
  io.hostCtrl.diffEnable := regfile(HostConfigReg.DiffEnable.id)(0)
  io.hostCtrl.ilaTrigger := regfile(HostConfigReg.IlaTrigger.id)(0)
  io.hostCtrl.enableSquash := regfile(HostConfigReg.EnableSquash.id)(0)
  io.hostCtrl.squashMaxFused := regfile(HostConfigReg.SquashMaxFused.id)(7, 0)
  io.memCtrl.memInit := regfile(HostConfigReg.MemInit.id) === 1.U
  io.memCtrl.memH2C := regfile(HostConfigReg.MemH2C.id) === 1.U
  io.memCtrl.memCPU := regfile(HostConfigReg.MemCPU.id)(0)
  io.memCtrl.seed := regfile(HostConfigReg.Seed.id)
  io.memCtrl.ramSizeMB := regfile(HostConfigReg.RamSizeMB.id)
  io.memCtrl.h2cSizeMB := regfile(HostConfigReg.H2CSizeMB.id)
  io.memCtrl.cpuAXIDelay := regfile(HostConfigReg.CpuAXIDelay.id)

  private def mergeByByte(oldData: UInt, newData: UInt, strb: UInt): UInt = {
    VecInit((0 until dataWidth / 8).map { i =>
      Mux(strb(i), newData(8 * i + 7, 8 * i), oldData(8 * i + 7, 8 * i))
    }).asUInt
  }

  val awaddr = Reg(UInt(addrWidth.W))
  val awValid = RegInit(false.B)
  val wdata = Reg(UInt(dataWidth.W))
  val wstrb = Reg(UInt((dataWidth / 8).W))
  val wValid = RegInit(false.B)
  val bValid = RegInit(false.B)

  val arReady = RegInit(true.B)
  val rValid = RegInit(false.B)
  val rData = Reg(UInt(dataWidth.W))

  // Once CfgReset is pending, stop admitting new AXI-Lite requests and wait for
  // all accepted write/read responses to drain before asserting cfgReset.
  val resetPending = regfile(HostConfigReg.CfgReset.id)(0)
  val acceptRequests = !reset.asBool && !resetPending
  io.cfgReset := resetPending && !awValid && !wValid && !bValid && !rValid

  io.axilite.aw.ready := acceptRequests && !awValid && !bValid
  io.axilite.w.ready := acceptRequests && !wValid && !bValid
  io.axilite.b.valid := bValid
  io.axilite.b.bits.resp := 0.U

  val awFire = io.axilite.aw.fire
  val wFire = io.axilite.w.fire
  val nextAwAddr = Mux(awFire, io.axilite.aw.bits.addr, awaddr)
  val nextWData = Mux(wFire, io.axilite.w.bits.data, wdata)
  val nextWStrb = Mux(wFire, io.axilite.w.bits.strb, wstrb)
  val doWrite = !bValid && (awValid || awFire) && (wValid || wFire)
  val writeWord = nextAwAddr(addrWidth - 1, 2)
  val writeIdx = writeWord(idxBits - 1, 0)

  when(awFire) {
    awaddr := io.axilite.aw.bits.addr
    awValid := true.B
  }
  when(wFire) {
    wdata := io.axilite.w.bits.data
    wstrb := io.axilite.w.bits.strb
    wValid := true.B
  }
  // Ignore software writes to MemInit/MemH2C and their active parameters while
  // the corresponding memory operation is in flight; recovering a stalled
  // operation requires CfgReset (when no downstream DDR AXI burst is in flight,
  // or with a full DDR reset).
  val memInitReg = Seq(HostConfigReg.MemInit, HostConfigReg.Seed, HostConfigReg.RamSizeMB)
    .map(_.id.U === writeWord)
    .reduce(_ || _)
  val memH2CReg = Seq(HostConfigReg.MemH2C, HostConfigReg.H2CSizeMB)
    .map(_.id.U === writeWord)
    .reduce(_ || _)
  val memOpBusy = (memInitReg && io.memCtrl.memInit) || (memH2CReg && io.memCtrl.memH2C)
  when(doWrite) {
    when(writeWord < numRegs.U && !memOpBusy) {
      regfile(writeIdx) := mergeByByte(regfile(writeIdx), nextWData, nextWStrb)
    }
    when(writeWord === HostConfigReg.IlaBaseLo.id.U && nextWStrb.orR) {
      ilaBase := Cat(regfile(HostConfigReg.IlaBaseHi.id), mergeByByte(regfile(writeIdx), nextWData, nextWStrb))
    }
    awValid := false.B
    wValid := false.B
    bValid := true.B
  }.elsewhen(bValid && io.axilite.b.ready) {
    bValid := false.B
  }

  io.axilite.ar.ready := acceptRequests && arReady
  io.axilite.r.valid := rValid
  io.axilite.r.bits.data := rData
  io.axilite.r.bits.resp := 0.U

  when(io.axilite.ar.fire) {
    val readWord = io.axilite.ar.bits.addr(addrWidth - 1, 2)
    val readIdx = readWord(idxBits - 1, 0)
    rData := Mux(readWord < numRegs.U, regfile(readIdx), 0.U)
    arReady := false.B
    rValid := true.B
  }.elsewhen(rValid && io.axilite.r.ready) {
    arReady := true.B
    rValid := false.B
  }

  when(io.memCtrl.memInit && io.memCtrl.memInitStatus =/= 0.U) {
    regfile(HostConfigReg.MemInit.id) := io.memCtrl.memInitStatus
  }
  when(io.memCtrl.memH2C && io.memCtrl.memH2CStatus =/= 0.U) {
    regfile(HostConfigReg.MemH2C.id) := io.memCtrl.memH2CStatus
  }
}
