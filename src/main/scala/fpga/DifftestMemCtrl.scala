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
import difftest.common.{AXI4Bundle, AXI4Stream, AXI4StreamBundle}

object MemInitState extends ChiselEnum {
  val sIdle, sSetup, sAddr, sData, sResp, sDone = Value
}

object H2CAXIs2MemState extends ChiselEnum {
  val sIdle, sReadPayload, sAddr, sData, sResp, sDone = Value
}

object H2CDrainPhase extends ChiselEnum {
  val pIdle, pActive, pDraining = Value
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

class H2CAXIs2Mem(
  val axisWidth: Int,
  val addrWidth: Int,
  val dataWidth: Int,
  val idWidth: Int,
  val userWidth: Int,
  val baseAddr: BigInt,
) extends Module {
  require(axisWidth % 8 == 0, s"AXIS width $axisWidth must be byte-aligned")
  require(dataWidth % 8 == 0, s"AXI data width $dataWidth must be byte-aligned")
  require(axisWidth % dataWidth == 0, s"AXIS width $axisWidth must be a multiple of AXI data width $dataWidth")
  require(isPow2(dataWidth / 8), s"AXI data width must be power-of-two bytes, got $dataWidth bits")
  require(
    baseAddr >= 0 && baseAddr < (BigInt(1) << addrWidth),
    s"H2C base address 0x${baseAddr.toString(16)} exceeds $addrWidth-bit AXI address",
  )

  val io = IO(new Bundle {
    val pcie_clock = Input(Clock())
    val enable = Input(Bool())
    val abort = Input(Bool())
    val sizeMB = Input(UInt(32.W))
    val axis = Flipped(new AXI4Stream(axisWidth))
    val axi = new AXI4Bundle(addrWidth, dataWidth, idWidth, userWidth)
    val busy = Output(Bool())
    val abortBusy = Output(Bool())
    val drainBusy = Output(Bool())
    val done = Output(Bool())
  })

  import H2CAXIs2MemState._
  import H2CDrainPhase._

  private val fifoDepth = 32
  private val chunksPerAxis = axisWidth / dataWidth
  private val chunkWidth = log2Ceil(chunksPerAxis).max(1)
  private val burstWidth = log2Ceil(chunksPerAxis + 1).max(1)
  private val beatBytes = dataWidth / 8

  private val state = RegInit(sIdle)
  private val axiBusy = state === sAddr || state === sData || state === sResp
  io.busy := axiBusy

  private val fifo = Module(new AsyncClockFIFO(new AXI4StreamBundle(axisWidth), fifoDepth))
  // 3-phase CDC drain protocol (pIdle / pActive / pDraining):
  //   - In pIdle (after reset or normal sDone completion), enableSync=0 and
  //     staleBeatPending=0, so io.axis.ready=0 (pure backpressure): a first load
  //     or tight reload never drops leading beats even if AXIS data arrives
  //     before MEM_H2C=1 finishes propagating.
  //   - On an explicit abort (io.abort from MEM_H2C=0 or CFG_RESET=1, even if
  //     MEM_H2C was already 0, or preemptive disable before sDone), pDraining
  //     waits for enableSyncAck=0 then toggles abortReqToggle.  On pcie_clock,
  //     if a stale beat is currently presented on io.axis.valid, stalePend issues
  //     exactly ONE discard handshake (not enqueued to FIFO) and only then
  //     acknowledges via abortDoneToggle, returning io.axis.ready to 0.
  private val drainPhase = RegInit(pIdle)
  private val pendingAbort = RegInit(false.B)
  private val abortReqToggle = RegInit(false.B)
  private val h2cActive = drainPhase === pActive
  private val enableReq = io.enable && h2cActive && !io.abort
  private val (enableSync, staleBeatPending, abortDoneToggle) = withClockAndReset(io.pcie_clock, reset) {
    val enSync = RegNext(RegNext(enableReq, false.B), false.B)
    val abSync = RegNext(RegNext(abortReqToggle, false.B), false.B)
    val abSyncD = RegNext(abSync, false.B)
    val stalePend = RegInit(false.B)
    val abDone = RegInit(false.B)
    when(enSync) {
      stalePend := false.B
    }.elsewhen(stalePend) {
      stalePend := false.B
    }.elsewhen((abSync =/= abSyncD) && io.axis.valid) {
      stalePend := true.B
    }
    when((abSync === abSyncD) && !stalePend) {
      abDone := abSync
    }
    (enSync, stalePend, abDone)
  }
  private val enableSyncAck = RegNext(RegNext(enableSync, false.B), false.B)
  private val abortAck = RegNext(RegNext(abortDoneToggle, false.B), false.B)
  io.abortBusy := io.abort || (drainPhase === pDraining) || pendingAbort || enableSyncAck || (abortAck =/= abortReqToggle)
  io.drainBusy := axiBusy || io.abortBusy

  switch(drainPhase) {
    is(pIdle) {
      when(io.abort || pendingAbort) {
        pendingAbort := true.B
        drainPhase := pDraining
      }.elsewhen(io.enable && !axiBusy && !enableSyncAck && (abortAck === abortReqToggle) && !fifo.io.deq.valid) {
        drainPhase := pActive
      }
    }
    is(pActive) {
      when(io.abort || !io.enable) {
        when(io.abort || state =/= sDone) {
          pendingAbort := true.B
        }
        drainPhase := pDraining
      }
    }
    is(pDraining) {
      val abortNow = pendingAbort || io.abort
      when(!enableSyncAck && (abortAck === abortReqToggle)) {
        when(abortNow) {
          abortReqToggle := !abortReqToggle
          pendingAbort := false.B
        }.otherwise {
          drainPhase := pIdle
        }
      }.elsewhen(io.abort) {
        pendingAbort := true.B
      }
    }
  }

  fifo.io.enqClock := io.pcie_clock
  fifo.io.enq.valid := io.axis.valid && enableSync
  fifo.io.enq.bits := io.axis.bits
  // Both enableSync and staleBeatPending live in io.pcie_clock and never
  // overlap; io.axis.ready stays 0 whenever idle or re-arming.
  io.axis.ready := Mux(enableSync, fifo.io.enq.ready, staleBeatPending)

  private val addr = RegInit(baseAddr.U(addrWidth.W))
  private val beatsLeft = RegInit(0.U((addrWidth + 1).W))
  private val payload = Reg(UInt(axisWidth.W))
  private val chunk = RegInit(0.U(chunkWidth.W))
  private val burstBeats = RegInit(0.U(burstWidth.W))
  private val burstBeat = RegInit(0.U(burstWidth.W))
  private val payloadWords = payload.asTypeOf(Vec(chunksPerAxis, UInt(dataWidth.W)))
  private val beatsInPayload = chunksPerAxis.U(burstWidth.W)

  io.axi.aw.valid := state === sAddr
  io.axi.aw.bits := 0.U.asTypeOf(io.axi.aw.bits)
  io.axi.aw.bits.addr := addr
  io.axi.aw.bits.len := burstBeats - 1.U
  io.axi.aw.bits.size := log2Ceil(beatBytes).U
  io.axi.aw.bits.burst := 1.U

  io.axi.w.valid := state === sData
  io.axi.w.bits.data := payloadWords(chunk)
  io.axi.w.bits.strb := Fill(beatBytes, 1.U(1.W))
  io.axi.w.bits.last := burstBeat === burstBeats - 1.U

  io.axi.b.ready := state === sResp
  io.axi.ar.valid := false.B
  io.axi.ar.bits := 0.U.asTypeOf(io.axi.ar.bits)
  io.axi.r.ready := false.B

  io.done := state === sDone
  fifo.io.deq.ready := Mux(io.enable && h2cActive, state === sReadPayload, true.B)

  when(!io.enable || !h2cActive) {
    when(!axiBusy) {
      state := sIdle
      addr := baseAddr.U(addrWidth.W)
      beatsLeft := (io.sizeMB << (20 - log2Ceil(beatBytes))).asUInt
    }.otherwise {
      // Complete any already-started AXI4 write (AW -> WLAST -> B) before
      // releasing the DDR bus and returning to sIdle.
      switch(state) {
        is(sAddr) {
          when(io.axi.aw.fire) {
            state := sData
          }
        }
        is(sData) {
          when(io.axi.w.fire) {
            addr := addr + beatBytes.U
            when(io.axi.w.bits.last) {
              state := sResp
            }.otherwise {
              chunk := chunk + 1.U
              burstBeat := burstBeat + 1.U
            }
          }
        }
        is(sResp) {
          when(io.axi.b.fire) {
            state := sIdle
            addr := baseAddr.U(addrWidth.W)
            beatsLeft := (io.sizeMB << (20 - log2Ceil(beatBytes))).asUInt
          }
        }
      }
    }
  }.otherwise {
    switch(state) {
      is(sIdle) {
        when(beatsLeft === 0.U) {
          state := sDone
        }.elsewhen(fifo.io.deq.valid) {
          state := sReadPayload
        }
      }
      is(sReadPayload) {
        when(fifo.io.deq.fire) {
          payload := fifo.io.deq.bits.data
          chunk := 0.U
          burstBeat := 0.U
          burstBeats := Mux(beatsLeft > beatsInPayload, beatsInPayload, beatsLeft(burstWidth - 1, 0))
          state := sAddr
        }
      }
      is(sAddr) {
        when(io.axi.aw.fire) {
          state := sData
        }
      }
      is(sData) {
        when(io.axi.w.fire) {
          addr := addr + beatBytes.U
          when(io.axi.w.bits.last) {
            state := sResp
          }.otherwise {
            chunk := chunk + 1.U
            burstBeat := burstBeat + 1.U
          }
        }
      }
      is(sResp) {
        when(io.axi.b.fire) {
          beatsLeft := beatsLeft - burstBeats.asTypeOf(beatsLeft)
          state := Mux(beatsLeft === burstBeats.asTypeOf(beatsLeft), sDone, sReadPayload)
        }
      }
      is(sDone) {
        when(!io.enable) {
          state := sIdle
        }
      }
    }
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
  private val beatBytes = dataWidth / 8
  require(isPow2(beatBytes), s"AXI data width must be power-of-two bytes, got $dataWidth bits")
  require(dataWidth % 64 == 0, s"AXI data width must be 64-bit aligned, got $dataWidth bits")
  private val wordsPerBeat = dataWidth / 64

  val io = IO(new Bundle {
    val ctrl = Flipped(new XDMAMemCtrlIO)
    val cpu_clock = Input(Clock())
    val pcie_clock = Input(Clock())
    val h2c = Flipped(new AXI4Stream(hostAxisWidth))
    val cpu = Flipped(new AXI4Bundle(addrWidth, dataWidth, idWidth, userWidth))
    val mem = new AXI4Bundle(addrWidth, dataWidth, idWidth, userWidth)
    val memBusy = Output(Bool())
  })

  import MemInitState._

  private val state = RegInit(sIdle)
  private val addr = RegInit(0.U(addrWidth.W))
  private val beatsLeft = RegInit(0.U((addrWidth + 1).W))
  private val burstBeats = Reg(UInt(9.W))
  private val beat = Reg(UInt(9.W))
  private val lfsr = RegInit(0.U(64.W))
  private val initBytesWidth = (addrWidth + 21).max(64)
  private val initSizeMB = Wire(UInt(initBytesWidth.W))
  initSizeMB := io.ctrl.ramSizeMB
  private val initBytes = (initSizeMB << 20)(initBytesWidth - 1, 0)
  private val maxInitBytes =
    if (baseAddr >= (BigInt(1) << addrWidth)) BigInt(0) else (BigInt(1) << addrWidth) - baseAddr
  private val initRangeError = io.ctrl.ramSizeMB =/= 0.U && initBytes > maxInitBytes.U(initBytesWidth.W)
  private val h2c = Module(new H2CAXIs2Mem(hostAxisWidth, addrWidth, dataWidth, idWidth, userWidth, baseAddr))
  private val memInitBusy = state === sAddr || state === sData || state === sResp
  private val h2cBusy = h2c.io.busy
  private val initCancelPending = RegInit(false.B)
  private val initZeroMode = RegInit(true.B)
  when(memInitBusy && !io.ctrl.memInit) {
    initCancelPending := true.B
  }

  // Gate and track CPU AXI4 transactions at the CPU ENTRY (before cpuDelay) on
  // io.cpu_clock (the same effective gated clock as cpuDelay and UVHS DDR AXI
  // aclk_en) so clock-gating pauses never double-count handshakes and any
  // request already accepted from the CPU — even while waiting inside cpuDelay
  // under non-zero CPU_AXI_DELAY — drains all the way through DDR and delivers
  // its B/RLAST back to io.cpu before memSrcCPU drops or CFG_RESET fires.
  private val cpuReqEnable = io.ctrl.memCPU && !io.ctrl.memInit && !io.ctrl.memH2C && !memInitBusy && !h2cBusy
  private val memSrcCPU = Wire(Bool())
  private val cpuInAwFire = Wire(Bool())
  private val cpuInWFire = Wire(Bool())
  private val cpuInWLast = Wire(Bool())
  private val cpuInArFire = Wire(Bool())

  private val (
    cpuDrainActive, cpuRegsBusy, allowCpuAw, allowCpuW, allowCpuAr,
  ) = withClockAndReset(io.cpu_clock, reset) {
    val drainActive = RegInit(true.B)
    val awCnt = RegInit(0.U(9.W))
    val wLastCnt = RegInit(0.U(9.W))
    val bCnt = RegInit(0.U(9.W))
    val arCnt = RegInit(0.U(9.W))
    val rLastCnt = RegInit(0.U(9.W))
    val inWBurst = RegInit(false.B)

    val awMinusWLast = awCnt - wLastCnt
    val awAhead = (awMinusWLast =/= 0.U) && !awMinusWLast(8)
    val wLastAhead = awMinusWLast(8)
    val regsBusy =
      (awCnt =/= bCnt) ||
        (awCnt =/= wLastCnt) ||
        inWBurst ||
        (arCnt =/= rLastCnt)

    // Withhold READY on new CPU requests while draining, while keeping the
    // counterpart write channel open for any already-started split AW/W write.
    val allowAw = !drainActive || wLastAhead || (inWBurst && (awMinusWLast === 0.U))
    val allowW = !drainActive || inWBurst || awAhead
    val allowAr = !drainActive

    drainActive := !cpuReqEnable
    when(cpuInAwFire) { awCnt := awCnt + 1.U }
    when(cpuInWFire && cpuInWLast) { wLastCnt := wLastCnt + 1.U }
    // Count responses at the CPU interface (after cpuDelay + Queue(2)) so the
    // final DDR B / RLAST is delivered to the CPU before memSrcCPU/cfgReset clears it.
    when(io.cpu.b.fire) { bCnt := bCnt + 1.U }
    when(cpuInArFire) { arCnt := arCnt + 1.U }
    when(io.cpu.r.fire && io.cpu.r.bits.last) { rLastCnt := rLastCnt + 1.U }
    when(cpuInWFire) { inWBurst := !cpuInWLast }

    (drainActive, regsBusy, allowAw, allowW, allowAr)
  }

  // While cpuReqEnable is 0 but io.cpu_clock has not yet observed the drain
  // edge (e.g., clock-gated pause just ending), hold cpuBusy/memSrcCPU high.
  private val cpuBusy = cpuRegsBusy || (!cpuReqEnable && !cpuDrainActive)

  io.memBusy := h2c.io.drainBusy || memInitBusy || cpuBusy
  private val start = io.ctrl.memInit && !h2cBusy && !cpuBusy && io.ctrl.ramSizeMB =/= 0.U && !initRangeError
  private val randomData = VecInit(lfsrWords(lfsr, wordsPerBeat)).asUInt
  private val nextState = stepLFSR(lfsr, wordsPerBeat)
  private val memDone = state === sDone
  // Retain DDR master ownership while any active AXI4 transaction completes
  // so aborting MEM_H2C / MEM_INIT / MEM_CPU or asserting CFG_RESET never
  // orphans DDR state.
  private val memSrcInit = (io.ctrl.memInit && !h2cBusy && !cpuBusy) || memInitBusy
  private val memSrcH2C = (io.ctrl.memH2C && !memSrcInit && !cpuBusy) || h2cBusy
  memSrcCPU := (io.ctrl.memCPU && !memSrcInit && !memSrcH2C) || cpuBusy
  private val memInitAxi = Wire(new AXI4Bundle(addrWidth, dataWidth, idWidth, userWidth))
  private val cpuDelayConfig = Module(new StableUIntCDC(32))
  cpuDelayConfig.io.destinationClock := io.cpu_clock
  cpuDelayConfig.io.in := io.ctrl.cpuAXIDelay
  // The CPU clock can be gated independently, so delay state must follow the AXI channel clock.
  private val cpuDelay = withClockAndReset(io.cpu_clock, reset) {
    Module(new AXI4DynamicDelayer(axiType))
  }

  h2c.io.pcie_clock := io.pcie_clock
  h2c.io.enable := io.ctrl.memH2C && !memSrcInit && !cpuBusy
  h2c.io.abort := io.ctrl.h2cAbort
  io.ctrl.h2cAbortBusy := h2c.io.abortBusy
  h2c.io.sizeMB := io.ctrl.h2cSizeMB
  h2c.io.axis <> io.h2c

  cpuDelay.io.enable := memSrcCPU
  cpuDelay.io.delayCycles := cpuDelayConfig.io.out
  cpuDelay.io.in.aw.valid := io.cpu.aw.valid && allowCpuAw
  cpuDelay.io.in.aw.bits := io.cpu.aw.bits
  io.cpu.aw.ready := cpuDelay.io.in.aw.ready && allowCpuAw

  cpuDelay.io.in.w.valid := io.cpu.w.valid && allowCpuW
  cpuDelay.io.in.w.bits := io.cpu.w.bits
  io.cpu.w.ready := cpuDelay.io.in.w.ready && allowCpuW

  cpuDelay.io.in.ar.valid := io.cpu.ar.valid && allowCpuAr
  cpuDelay.io.in.ar.bits := io.cpu.ar.bits
  io.cpu.ar.ready := cpuDelay.io.in.ar.ready && allowCpuAr

  cpuInAwFire := cpuDelay.io.in.aw.fire
  cpuInWFire := cpuDelay.io.in.w.fire
  cpuInWLast := io.cpu.w.bits.last
  cpuInArFire := cpuDelay.io.in.ar.fire
  // Keep mode gating and CPU response arbitration off the same ready/valid path.
  withClockAndReset(io.cpu_clock, reset) {
    io.cpu.r <> Queue(cpuDelay.io.in.r, entries = 2, pipe = false, flow = false)
    io.cpu.b <> Queue(cpuDelay.io.in.b, entries = 2, pipe = false, flow = false)
  }

  io.ctrl.memStatus := MuxCase(
    0.U(2.W),
    Seq(
      (io.ctrl.memInit && initRangeError) -> 3.U(2.W),
      (io.ctrl.memInit && memDone) -> 2.U(2.W),
      (io.ctrl.memH2C && h2c.io.done) -> 2.U(2.W),
    ),
  )

  memInitAxi.aw.valid := state === sAddr
  memInitAxi.aw.bits := 0.U.asTypeOf(memInitAxi.aw.bits)
  memInitAxi.aw.bits.addr := addr
  memInitAxi.aw.bits.len := burstBeats(7, 0) - 1.U
  memInitAxi.aw.bits.size := log2Ceil(beatBytes).U
  memInitAxi.aw.bits.burst := 1.U

  memInitAxi.w.valid := state === sData
  memInitAxi.w.bits.data := Mux(initZeroMode, 0.U, randomData)
  memInitAxi.w.bits.strb := Fill(beatBytes, 1.U(1.W))
  memInitAxi.w.bits.last := beat === burstBeats - 1.U

  memInitAxi.b.ready := state === sResp
  memInitAxi.ar.valid := false.B
  memInitAxi.ar.bits := 0.U.asTypeOf(memInitAxi.ar.bits)
  memInitAxi.r.ready := false.B

  connectMux(Seq(cpuDelay.io.out -> memSrcCPU, h2c.io.axi -> memSrcH2C, memInitAxi -> memSrcInit))

  switch(state) {
    is(sIdle) {
      initCancelPending := false.B
      when(start) {
        val seedState = nextLFSR(Cat(0.U(32.W), io.ctrl.seed))
        val initFirstWord = Mux(io.ctrl.seed === 0.U, 0.U, seedState)
        initZeroMode := io.ctrl.seed === 0.U
        addr := baseAddr.U
        beatsLeft := (io.ctrl.ramSizeMB << (20 - log2Ceil(beatBytes))).asUInt
        lfsr := seedState
        printf(
          p"[FPGA_SIM] Memory random init with seed = ${io.ctrl.seed}, first word = 0x${Hexadecimal(initFirstWord)}\n"
        )
        state := sSetup
      }
    }
    is(sSetup) {
      when(!io.ctrl.memInit) {
        state := sIdle
      }.otherwise {
        burstBeats := Mux(beatsLeft > 256.U, 256.U, beatsLeft(8, 0))
        beat := 0.U
        state := Mux(beatsLeft === 0.U, sDone, sAddr)
      }
    }
    is(sAddr) {
      when(memInitAxi.aw.fire) {
        state := sData
      }
    }
    is(sData) {
      when(memInitAxi.w.fire) {
        beat := beat + 1.U
        lfsr := nextState
        when(memInitAxi.w.bits.last) {
          state := sResp
        }
      }
    }
    is(sResp) {
      when(memInitAxi.b.fire) {
        val clearedBeats = burstBeats.asTypeOf(beatsLeft)
        val cancelled = initCancelPending || !io.ctrl.memInit
        initCancelPending := false.B
        beatsLeft := beatsLeft - clearedBeats
        addr := addr + (burstBeats << log2Ceil(beatBytes)).asUInt
        state := Mux(cancelled, sIdle, Mux(beatsLeft === clearedBeats, sDone, sSetup))
      }
    }
    is(sDone) {
      when(!io.ctrl.memInit) {
        state := sIdle
      }
    }
  }

  private def nextLFSR(state: UInt): UInt = {
    val bit = state(0) ^ state(1) ^ state(3) ^ state(4)
    val next = Cat(bit, state(state.getWidth - 1, 1))
    Mux(next === 0.U, 1.U, next)
  }

  private def lfsrWords(state: UInt, n: Int): Seq[UInt] =
    Seq.iterate(state, n)(nextLFSR)

  private def stepLFSR(state: UInt, n: Int): UInt =
    (0 until n).foldLeft(state) { case (s, _) => nextLFSR(s) }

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
