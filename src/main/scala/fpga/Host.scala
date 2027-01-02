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

package difftest.fpga

import chisel3._
import chisel3.experimental.{noPrefix, prefix}
import chisel3.util._
import difftest.DifftestMemIO
import difftest.common.{AXI4Bundle, AXI4LiteBundle, AXI4Stream}
import difftest.gateway.{FpgaDiffIO, Gateway, GatewayResult}
import difftest.util.PipelineConnect

class Difftest2AXIs(
  val difftest_width: Int,
  val axis_width: Int,
  val idle_timeout_cycles: Int = 200000,
) extends Module {
  require(idle_timeout_cycles > 0, "transport idle timeout must be positive")
  val io = IO(new Bundle {
    val hostClock = Input(Clock()) // Read clock
    val difftest = Flipped(new FpgaDiffIO(difftest_width))
    val axis = new AXI4Stream(axis_width)
  })

  val numPacketPerRange = 8 // packet in each range
  val pkt_id_w = 8 // pkt = (difftest_data, pkt_id)
  val axis_send_len = (difftest_width + pkt_id_w + axis_width - 1) / axis_width
  val payload_width = axis_send_len * axis_width
  val payload_pad_width = payload_width - difftest_width - pkt_id_w
  val fifo_depth = 16
  require(payload_pad_width >= 8, "transport idle drain needs one outer padding byte")

  // Read clock domain
  withClock(io.hostClock) {
    val fifo = Module(new AsyncClockFIFO(UInt(difftest_width.W), fifo_depth, axis_width))
    fifo.io.enqClock := clock
    fifo.io.enq <> io.difftest

    val rangeActive = RegInit(false.B)
    val packetValid = RegInit(false.B)
    val packetBeats = RegInit(VecInit(Seq.fill(axis_send_len)(0.U(axis_width.W))))
    val sendCnt = RegInit(0.U(log2Ceil(axis_send_len).W))
    val sendLast = sendCnt === (axis_send_len - 1).U
    val counter = RegInit(0.U(3.W)) // 0 to 7
    val currentPktID = RegInit(0.U(pkt_id_w.W))
    val sendPacketEnd = counter === (numPacketPerRange - 1).U

    val idleCount = RegInit(0.U(math.max(1, log2Ceil(idle_timeout_cycles)).W))
    val draining = RegInit(false.B)
    val idleWaiting = rangeActive && !packetValid && !fifo.io.deq.valid && !draining
    val idleExpired = idleWaiting && idleCount >= (idle_timeout_cycles - 1).U
    when(!idleWaiting) {
      idleCount := 0.U
    }.elsewhen(!idleExpired) {
      idleCount := idleCount + 1.U
    }
    when(idleExpired) { draining := true.B }
    when(!rangeActive || (packetValid && io.axis.fire && sendLast && sendPacketEnd)) {
      draining := false.B
    }

    val startTransfer = !rangeActive && fifo.io.deq.valid
    val loadReal = fifo.io.deq.valid && (!rangeActive || !packetValid)
    val loadPadding = rangeActive && !packetValid && !fifo.io.deq.valid && (draining || idleExpired)
    val loadPacket = loadReal || loadPadding
    // Outer padding[0]=1 is discarded by the host before the stateful Batch parser.
    val packetData = Mux(loadPadding, 0.U(difftest_width.W), fifo.io.deq.bits)
    val packetPadding = Mux(loadPadding, 1.U(payload_pad_width.W), 0.U(payload_pad_width.W))
    val packetPayload = Cat(packetPadding, packetData, currentPktID)
    val packetPayloadBeats = packetPayload.asTypeOf(Vec(axis_send_len, UInt(axis_width.W)))

    fifo.io.deq.ready := loadReal

    when(startTransfer) {
      rangeActive := true.B
      counter := 0.U
    }

    when(loadPacket) {
      packetBeats := packetPayloadBeats
      packetValid := true.B
      sendCnt := 0.U
    }.elsewhen(packetValid && io.axis.fire) {
      when(sendLast) {
        packetValid := false.B
        sendCnt := 0.U
        when(sendPacketEnd) {
          // Last packet in range, finish transfer
          rangeActive := false.B
          counter := 0.U
          currentPktID := currentPktID + 1.U // Increment ID for next range
        }.otherwise {
          counter := counter + 1.U
        }
      }.otherwise {
        sendCnt := sendCnt + 1.U
      }
    }

    // AXI output
    io.axis.valid := packetValid
    io.axis.bits.data := packetBeats(sendCnt)
    io.axis.bits.keep := Fill(axis_width / 8, 1.U(1.W))
    io.axis.bits.last := packetValid && sendLast && sendPacketEnd
  }
}

class HostEndpoint(
  val diffWidth: Int,
  val axisWidth: Int,
) extends Module {
  val io = IO(new Bundle {
    val difftest = Flipped(new FpgaDiffIO(diffWidth))
    val to_host_axis = new AXI4Stream(axisWidth)
    val hostClock = Input(Clock())
  })

  // Instantiate the converter module
  val diff2axis = Module(new Difftest2AXIs(diffWidth, axisWidth))

  // Connect clock signals
  diff2axis.io.hostClock := io.hostClock
  PipelineConnect(io.difftest, diff2axis.io.difftest, diff2axis.io.difftest.fire)

  // AXI-Stream output domain (host clock)
  io.to_host_axis <> diff2axis.io.axis
}

/** Shared FPGA DiffTest host bridge (`HostConfigBar`, `HostEndpoint`, optional `DifftestMemCtrl`). */
object DifftestFpgaHost {
  def connect(
    gateway: GatewayResult,
    refClock: Clock,
    refReset: Bool,
    cpuClock: Clock,
    hostClock: Clock,
    toHostAxis: AXI4Stream,
    fromHostAxis: AXI4Stream,
    cfgAxilite: AXI4LiteBundle,
    cpuMemIO: Option[DifftestMemIO],
    memBaseAddr: BigInt = 0x80000000L,
    toHostEnable: Bool = true.B,
    onMemOut: AXI4Bundle => Unit,
  ): HostCtrlIO = noPrefix {
    prefix("difftest") {
      val fpgaIO = gateway.fpgaIO.getOrElse(
        throw new IllegalArgumentException("DifftestFpgaHost requires FPGA DiffTest config ('F')")
      )
      val cfgResetReq = WireInit(false.B)
      val cfgReset = withClockAndReset(refClock, refReset) {
        val cnt = RegInit(0.U(4.W))
        when(cfgResetReq && cnt === 0.U) {
          cnt := 10.U
        }.elsewhen(cnt =/= 0.U) {
          cnt := cnt - 1.U
        }
        cnt =/= 0.U
      }
      withClockAndReset(refClock, refReset || cfgReset) {
        val cfg = Module(new HostConfigBar(hasMemCtrl = cpuMemIO.isDefined))
        cfgResetReq := cfg.io.cfgReset
        val hostCtrl = cfg.io.hostCtrl
        val host = Module(new HostEndpoint(fpgaIO.bits.getWidth, Gateway.hostAxisWidth))

        host.io.difftest.valid := fpgaIO.valid && hostCtrl.diffEnable
        host.io.difftest.bits := fpgaIO.bits
        fpgaIO.ready := Mux(hostCtrl.diffEnable, host.io.difftest.ready, true.B)
        host.io.hostClock := hostClock
        toHostAxis.valid := host.io.to_host_axis.valid && toHostEnable
        toHostAxis.bits := host.io.to_host_axis.bits
        host.io.to_host_axis.ready := toHostAxis.ready && toHostEnable
        cfg.io.axilite <> cfgAxilite

        gateway.fpgaSquashEnable.foreach(_ := hostCtrl.enableSquash)
        gateway.fpgaSquashMaxFused.foreach(_ := hostCtrl.squashMaxFused)
        gateway.fpgaIlaBase.foreach(_ := cfg.io.ilaBase)
        gateway.fpgaIlaSize.foreach(_ := Mux(hostCtrl.diffEnable, cfg.io.ilaSize, 0.U))

        cfg.io.memCtrl.memStatus := 0.U
        fromHostAxis.ready := false.B
        cpuMemIO.foreach { case DifftestMemIO(cpuRecord, memRecord) =>
          val memCtrl = Module(
            new DifftestMemCtrl(AXI4Bundle.typeOf(cpuRecord), Gateway.hostAxisWidth, baseAddr = memBaseAddr)
          )
          memCtrl.io.ctrl <> cfg.io.memCtrl
          memCtrl.io.cpuClock := cpuClock
          memCtrl.io.hostClock := hostClock
          memCtrl.io.h2c <> fromHostAxis
          AXI4Bundle.connectRecord(memCtrl.io.cpu, cpuRecord)
          memRecord match {
            case Some(record) => AXI4Bundle.connectRecord(record, memCtrl.io.mem)
            case None         => onMemOut(memCtrl.io.mem)
          }
        }
        hostCtrl
      }
    }
  }
}
