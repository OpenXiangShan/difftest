/***************************************************************************************
 * Copyright (c) 2026 Beijing Institute of Open Source Chip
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
import difftest.DifftestMemIO
import difftest.common.{AXI4Bundle, AXI4Stream}

object H2CSparse {
  val TagRaw = 0x48324352L // H2CR
  val TagZero = 0x4832435aL // H2CZ
  val PageBytes = 4096
}

private object MemLoaderState extends ChiselEnum {
  val sIdle, sReadHeader, sReadPayload, sSetup, sAddr, sData, sResp, sDone, sError = Value
}

private object MemLoaderMode extends ChiselEnum {
  val mInit, mLinear, mSparse = Value
}

class AsyncClockFIFO[T <: Data](gen: T, depth: Int, bankWidth: Int = 0) extends Module {
  require(isPow2(depth), s"AsyncClockFIFO depth must be power-of-two, got $depth")
  require(depth >= 4, s"AsyncClockFIFO depth must be at least 4, got $depth")
  require(bankWidth >= 0, s"AsyncClockFIFO bankWidth must be non-negative, got $bankWidth")

  val io = IO(new Bundle {
    val enqClock = Input(Clock())
    val enq = Flipped(Decoupled(gen))
    val deq = Decoupled(gen)
  })

  private val idxWidth = log2Ceil(depth)
  private val ptrWidth = idxWidth + 1
  private val dataWidth = io.enq.bits.asUInt.getWidth
  private val useBankedMem = bankWidth > 0 && bankWidth < dataWidth
  private val numBanks = if (useBankedMem) (dataWidth + bankWidth - 1) / bankWidth else 0
  private val bankedWidth = if (useBankedMem) numBanks * bankWidth else 0
  private val bankPadWidth = if (useBankedMem) bankedWidth - dataWidth else 0
  private val mem = if (useBankedMem) None else Some(Mem(depth, gen))
  private val memBanks =
    if (useBankedMem) Some(Seq.fill(numBanks)(Mem(depth, UInt(bankWidth.W)))) else None

  private def binToGray(x: UInt): UInt = (x >> 1) ^ x

  private def readMem(addr: UInt): T = {
    val out = Wire(chiselTypeOf(io.deq.bits))
    if (useBankedMem) {
      val bankOut = Wire(Vec(numBanks, UInt(bankWidth.W)))
      memBanks.get.zipWithIndex.foreach { case (bank, i) =>
        bankOut(i) := bank.read(addr)
      }
      out := bankOut.asUInt(dataWidth - 1, 0).asTypeOf(out)
    } else {
      out := mem.get.read(addr)
    }
    out
  }

  private def writeMem(addr: UInt, data: T): Unit = {
    if (useBankedMem) {
      val dataUInt = data.asUInt
      val writePayload =
        if (bankPadWidth > 0) {
          Cat(0.U(bankPadWidth.W), dataUInt)
        } else {
          dataUInt
        }
      val writeBanks = writePayload.asTypeOf(Vec(numBanks, UInt(bankWidth.W)))
      memBanks.get.zipWithIndex.foreach { case (bank, i) =>
        bank.write(addr, writeBanks(i))
      }
    } else {
      mem.get.write(addr, data)
    }
  }

  private val rdPtrBin = RegInit(0.U(ptrWidth.W))
  private val rdPtrGray = RegInit(0.U(ptrWidth.W))

  private val (wrPtrBin, wrPtrGray) = withClockAndReset(io.enqClock, reset) {
    val bin = RegInit(0.U(ptrWidth.W))
    val gray = RegInit(0.U(ptrWidth.W))
    (bin, gray)
  }

  private val wrPtrGraySync = RegNext(RegNext(wrPtrGray, 0.U), 0.U)
  private val empty = wrPtrGraySync === rdPtrGray

  io.deq.valid := !empty
  io.deq.bits := readMem(rdPtrBin(idxWidth - 1, 0))
  when(io.deq.fire) {
    val next = rdPtrBin + 1.U
    rdPtrBin := next
    rdPtrGray := binToGray(next)
  }

  withClockAndReset(io.enqClock, reset) {
    val rdPtrGraySync = RegNext(RegNext(rdPtrGray, 0.U), 0.U)
    val wrPtrBinNext = wrPtrBin + 1.U
    val wrPtrGrayNext = binToGray(wrPtrBinNext)
    val full = wrPtrGrayNext === Cat(
      ~rdPtrGraySync(ptrWidth - 1, ptrWidth - 2),
      rdPtrGraySync(ptrWidth - 3, 0),
    )

    io.enq.ready := !full
    when(io.enq.fire) {
      writeMem(wrPtrBin(idxWidth - 1, 0), io.enq.bits)
      wrPtrBin := wrPtrBinNext
      wrPtrGray := wrPtrGrayNext
    }
  }
}

private[fpga] class MemLoader(axiType: AXI4Bundle, axisWidth: Int, baseAddr: BigInt) extends Module {
  import H2CSparse._
  import MemLoaderMode._
  import MemLoaderState._

  private val addrWidth = axiType.addrWidth
  private val dataWidth = axiType.dataWidth
  private val axisBytes = axisWidth / 8
  private val beatBytes = dataWidth / 8
  require(axisWidth >= 64 && axisWidth % 8 == 0 && isPow2(axisBytes) && PageBytes % axisBytes == 0)
  require(dataWidth % 64 == 0 && isPow2(beatBytes) && axisWidth % dataWidth == 0 && PageBytes % beatBytes == 0)
  require(baseAddr >= 0 && baseAddr < (BigInt(1) << addrWidth) && baseAddr % beatBytes == 0)

  val io = IO(new Bundle {
    val memInit = Input(Bool())
    val memH2C = Input(Bool())
    val memH2CSparse = Input(Bool())
    val seed = Input(UInt(32.W))
    val ramSizeMB = Input(UInt(32.W))
    val h2cSizeMB = Input(UInt(32.W))
    val hostClock = Input(Clock())
    val h2c = Flipped(new AXI4Stream(axisWidth))
    val axi = new AXI4Bundle(addrWidth, dataWidth, axiType.idWidth, axiType.userWidth)
    val axiBusy = Output(Bool())
    val status = Output(UInt(2.W))
  })

  private val beatShift = log2Ceil(beatBytes)
  private val wordsPerBeat = dataWidth / 64
  private val beatsPer4KB = PageBytes / beatBytes
  private val maxBurstBeats = beatsPer4KB.min(256)
  private val chunksPerAxis = axisWidth / dataWidth
  private val maxAddrBytes = (BigInt(1) << addrWidth) - baseAddr
  private val activeReq = io.memInit || io.memH2C
  private val reqSizeMB = Mux(io.memInit, io.ramSizeMB, io.h2cSizeMB)
  private val reqBytes = reqSizeMB << 20
  private val totalBeats = reqSizeMB << (20 - beatShift)
  private val rangeError = (reqSizeMB =/= 0.U && reqBytes > maxAddrBytes.U) ||
    (!io.memInit && io.ramSizeMB =/= 0.U && io.h2cSizeMB > io.ramSizeMB)

  private val fifo = Module(new AsyncClockFIFO(UInt(axisWidth.W), 32))
  private val enableSync = withClockAndReset(io.hostClock, reset) {
    RegNext(RegNext(io.memH2C && !io.memInit, false.B), false.B)
  }
  fifo.io.enqClock := io.hostClock
  fifo.io.enq.valid := io.h2c.valid && enableSync
  fifo.io.enq.bits := io.h2c.bits.data
  io.h2c.ready := fifo.io.enq.ready && enableSync

  private val state = RegInit(sIdle)
  private val mode = RegInit(mInit)
  private val isInit = mode === mInit
  private val zeroData = Reg(Bool())
  private val needsPayload = !isInit && !zeroData
  private val inAxiTxn = state === sAddr || state === sData || state === sResp
  private val reqActiveForMode = Mux(isInit, io.memInit, !io.memInit && io.memH2C)
  private val abortTxn = RegInit(false.B)
  private val addr = Reg(UInt(addrWidth.W))
  private val totalBeatsLeft = Reg(chiselTypeOf(totalBeats))
  private val cmdBeatsLeft = Reg(chiselTypeOf(totalBeats))
  private val burstBeats = Reg(UInt(9.W))
  private val burstBeat = Reg(UInt(9.W))
  private val lfsr = Reg(UInt(64.W))
  private val lfsrSteps = Seq.iterate(lfsr, wordsPerBeat + 1)(nextLFSR)
  private val randomData = VecInit(lfsrSteps.init).asUInt
  private val payload = Reg(UInt(axisWidth.W))
  private val chunk = Reg(UInt(log2Ceil(chunksPerAxis).max(1).W))
  private val payloadBeatsLeft = RegInit(0.U(log2Ceil(chunksPerAxis + 1).W))
  private val payloadWords = payload.asTypeOf(Vec(chunksPerAxis, UInt(dataWidth.W)))
  private val payloadWord = if (chunksPerAxis == 1) payload else payloadWords(chunk)

  io.axiBusy := inAxiTxn
  io.status := Mux(state === sError, 3.U(2.W), Mux(state === sDone, 2.U(2.W), 0.U(2.W)))
  // Drain rejected H2C transfers so the host can finish write() and poll the error.
  fifo.io.deq.ready := activeReq && (state === sReadHeader || state === sReadPayload || (state === sError && !isInit))

  private def nextBurstBeats(availPayload: UInt): UInt = {
    val beatsTo4KB = if (beatsPer4KB == 1) 1.U else beatsPer4KB.U - addr.pad(12)(11, beatShift)
    cmdBeatsLeft.min(maxBurstBeats.U).min(beatsTo4KB).min(availPayload)
  }

  io.axi.aw.valid := state === sAddr
  io.axi.aw.bits := 0.U.asTypeOf(io.axi.aw.bits)
  io.axi.aw.bits.addr := addr
  io.axi.aw.bits.len := burstBeats - 1.U
  io.axi.aw.bits.size := beatShift.U
  io.axi.aw.bits.burst := 1.U

  io.axi.w.valid := state === sData
  io.axi.w.bits.data := Mux(zeroData, 0.U, Mux(isInit, randomData, payloadWord))
  io.axi.w.bits.strb := Fill(beatBytes, 1.U(1.W))
  io.axi.w.bits.last := burstBeat === burstBeats - 1.U

  io.axi.b.ready := state === sResp
  io.axi.ar.valid := false.B
  io.axi.ar.bits := 0.U.asTypeOf(io.axi.ar.bits)
  io.axi.r.ready := false.B

  when(inAxiTxn && !reqActiveForMode) {
    abortTxn := true.B
  }

  when((!activeReq || (state =/= sIdle && !reqActiveForMode)) && !inAxiTxn) {
    state := sIdle
    payloadBeatsLeft := 0.U
    abortTxn := false.B
  }.otherwise {
    switch(state) {
      is(sIdle) {
        mode := Mux(io.memInit, mInit, Mux(io.memH2CSparse, mSparse, mLinear))
        addr := baseAddr.U
        totalBeatsLeft := totalBeats
        cmdBeatsLeft := totalBeats
        zeroData := io.memInit && io.seed === 0.U
        when(rangeError) {
          state := sError
        }.elsewhen(io.memInit) {
          when(reqSizeMB =/= 0.U) {
            val seedState = nextLFSR(Cat(0.U(32.W), io.seed))
            val initFirstWord = Mux(io.seed === 0.U, 0.U, seedState)
            lfsr := seedState
            printf(
              p"[FPGA_SIM] Memory random init with seed = ${io.seed}, first word = 0x${Hexadecimal(initFirstWord)}\n"
            )
            state := sSetup
          }
        }.elsewhen(reqSizeMB === 0.U) {
          state := sDone
        }.otherwise {
          state := Mux(io.memH2CSparse, sReadHeader, sReadPayload)
        }
      }
      is(sReadHeader) {
        when(fifo.io.deq.fire) {
          val tag = fifo.io.deq.bits(31, 0)
          val pages = fifo.io.deq.bits(63, 32)
          val isRaw = tag === TagRaw.U
          val isZero = tag === TagZero.U
          val cmdBeats = (pages << (12 - beatShift)).asUInt
          when((isRaw || isZero) && pages =/= 0.U && cmdBeats <= totalBeatsLeft) {
            cmdBeatsLeft := cmdBeats
            zeroData := isZero
            state := Mux(isZero, sSetup, sReadPayload)
          }.otherwise {
            state := sError
          }
        }
      }
      is(sReadPayload) {
        when(fifo.io.deq.fire) {
          payload := fifo.io.deq.bits
          payloadBeatsLeft := chunksPerAxis.U
          chunk := 0.U
          burstBeats := nextBurstBeats(chunksPerAxis.U)
          burstBeat := 0.U
          state := sAddr
        }
      }
      is(sSetup) {
        burstBeats := nextBurstBeats(Mux(needsPayload, payloadBeatsLeft, maxBurstBeats.U))
        burstBeat := 0.U
        state := sAddr
      }
      is(sAddr) {
        when(io.axi.aw.fire) {
          state := sData
        }
      }
      is(sData) {
        when(io.axi.w.fire) {
          addr := addr + beatBytes.U
          burstBeat := burstBeat + 1.U
          when(isInit) {
            lfsr := lfsrSteps.last
          }
          when(needsPayload) {
            chunk := chunk + 1.U
            payloadBeatsLeft := payloadBeatsLeft - 1.U
          }
          when(io.axi.w.bits.last) {
            state := sResp
          }
        }
      }
      is(sResp) {
        when(io.axi.b.fire) {
          when(abortTxn || !reqActiveForMode) {
            state := sIdle
            payloadBeatsLeft := 0.U
            abortTxn := false.B
          }.elsewhen(io.axi.b.bits.resp =/= 0.U) {
            state := sError
          }.otherwise {
            totalBeatsLeft := totalBeatsLeft - burstBeats
            cmdBeatsLeft := cmdBeatsLeft - burstBeats
            when(totalBeatsLeft === burstBeats) {
              state := sDone
            }.elsewhen(mode === mSparse && cmdBeatsLeft === burstBeats) {
              state := sReadHeader
            }.elsewhen(needsPayload && payloadBeatsLeft === 0.U) {
              state := sReadPayload
            }.otherwise {
              state := sSetup
            }
          }
        }
      }
    }
  }

  private def nextLFSR(state: UInt): UInt = {
    val bit = state(0) ^ state(1) ^ state(3) ^ state(4)
    val next = Cat(bit, state(state.getWidth - 1, 1))
    Mux(next === 0.U, 1.U, next)
  }
}

private[fpga] class StableUIntCDC(width: Int) extends Module {
  require(width > 0, s"CDC width must be positive, got $width")

  val io = IO(new Bundle {
    val destinationClock = Input(Clock())
    val in = Input(UInt(width.W))
    val out = Output(UInt(width.W))
  })

  private val sourceValue = RegInit(0.U(width.W))
  private val request = RegInit(false.B)
  private val acknowledge = Wire(Bool())
  private val acknowledgeSync = RegNext(RegNext(acknowledge, false.B), false.B)
  when(request === acknowledgeSync && io.in =/= sourceValue) {
    sourceValue := io.in
    request := ~request
  }

  // The source value remains stable until the request has crossed and returned.
  io.out := withClockAndReset(io.destinationClock, reset) {
    val requestSync = RegNext(RegNext(request, false.B), false.B)
    val requestSeen = RegInit(false.B)
    val value = RegInit(0.U(width.W))
    when(requestSync =/= requestSeen) {
      value := sourceValue
      requestSeen := requestSync
    }
    acknowledge := requestSeen
    value
  }
}

class DifftestMemCtrl(
  axiType: AXI4Bundle,
  hostAxisWidth: Int,
  baseAddr: BigInt,
) extends Module {
  private val addrWidth = axiType.addrWidth
  private val dataWidth = axiType.dataWidth
  private val idWidth = axiType.idWidth
  private val userWidth = axiType.userWidth

  val io = IO(new Bundle {
    val ctrl = Flipped(new HostMemCtrlIO)
    val cpuClock = Input(Clock())
    val hostClock = Input(Clock())
    val h2c = Flipped(new AXI4Stream(hostAxisWidth))
    val cpu = Flipped(new AXI4Bundle(addrWidth, dataWidth, idWidth, userWidth))
    val mem = new AXI4Bundle(addrWidth, dataWidth, idWidth, userWidth)
  })

  private val loaderReq = io.ctrl.memInit || io.ctrl.memH2C
  private val loader = Module(new MemLoader(axiType, hostAxisWidth, baseAddr))
  private val memSrcLoader = loaderReq || loader.io.axiBusy
  private val memSrcCPU = io.ctrl.memCPU && !memSrcLoader
  loader.io.memInit := io.ctrl.memInit
  loader.io.memH2C := io.ctrl.memH2C
  loader.io.memH2CSparse := io.ctrl.memH2CSparse
  loader.io.seed := io.ctrl.seed
  loader.io.ramSizeMB := io.ctrl.ramSizeMB
  loader.io.h2cSizeMB := io.ctrl.h2cSizeMB
  loader.io.hostClock := io.hostClock
  loader.io.h2c <> io.h2c
  io.ctrl.memStatus := Mux(loaderReq, loader.io.status, 0.U(2.W))

  private val cpuDelayConfig = Module(new StableUIntCDC(32))
  cpuDelayConfig.io.destinationClock := io.cpuClock
  cpuDelayConfig.io.in := io.ctrl.cpuAXIDelay
  // The CPU clock can be gated independently, so delay state must follow the AXI channel clock.
  private val cpuDelay = withClockAndReset(io.cpuClock, reset) {
    Module(new AXI4DynamicDelayer(axiType))
  }

  cpuDelay.io.enable := memSrcCPU
  cpuDelay.io.delayCycles := cpuDelayConfig.io.out
  cpuDelay.io.in.aw <> io.cpu.aw
  cpuDelay.io.in.w <> io.cpu.w
  cpuDelay.io.in.ar <> io.cpu.ar
  // Keep mode gating and CPU response arbitration off the same ready/valid path.
  withClockAndReset(io.cpuClock, reset) {
    io.cpu.r <> Queue(cpuDelay.io.in.r, entries = 2, pipe = false, flow = false)
    io.cpu.b <> Queue(cpuDelay.io.in.b, entries = 2, pipe = false, flow = false)
  }

  connectMux(Seq(cpuDelay.io.out -> memSrcCPU, loader.io.axi -> memSrcLoader))

  private def connectMux(vAxis: Seq[(AXI4Bundle, Bool)]): Unit = {
    require(vAxis.nonEmpty)
    Seq("aw", "w", "ar").foreach { name =>
      val out = io.mem.elements(name).asInstanceOf[ReadyValidIO[Data]]
      val in = vAxis.map { case (axis, valid) =>
        axis.elements(name).asInstanceOf[ReadyValidIO[Data]] -> valid
      }
      out.valid := in.map { case (port, valid) => port.valid && valid }.reduce(_ || _)
      out.bits := Mux1H(in.map { case (port, valid) => valid -> port.bits.asUInt }).asTypeOf(out.bits)
      in.foreach { case (port, valid) =>
        port.ready := out.ready && valid
      }
    }
    Seq("b", "r").foreach { name =>
      val in = io.mem.elements(name).asInstanceOf[ReadyValidIO[Data]]
      val out = vAxis.map { case (axis, valid) =>
        axis.elements(name).asInstanceOf[ReadyValidIO[Data]] -> valid
      }
      out.foreach { case (port, valid) =>
        port.valid := in.valid && valid
        port.bits := in.bits.asUInt.asTypeOf(port.bits)
      }
      in.ready := Mux1H(out.map { case (port, valid) => valid -> port.ready })
    }
  }
}

object DifftestMemCtrl {
  def exposeIO(cpu: Record, mem: Record, name: String = "bore_"): DifftestMemIO = {
    val cpuPort = IO(AXI4Bundle.typeOf(cpu)).suggestName(s"${name}CpuAXI")
    AXI4Bundle.connectRecord(cpuPort, cpu)
    val memPort = IO(Flipped(AXI4Bundle.typeOf(mem))).suggestName(s"${name}MemAXI")
    AXI4Bundle.connectRecord(mem, memPort)
    DifftestMemIO(cpuPort, Some(memPort))
  }
}
