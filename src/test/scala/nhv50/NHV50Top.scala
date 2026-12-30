// Generator for the released NHV50 SoC. All DiffTest transports use this top.
package difftest.nhv50

import chisel3._
import chisel3.experimental.ExtModule
import chisel3.stage.ChiselGeneratorAnnotation
import circt.stage.ChiselStage
import difftest._
import difftest.common.FileControl

// The default FPGA trap filter drops code. NHV50 needs a0 to distinguish
// success from a failed XSTrap, including when the failure path is squashed.
class NHV50Trap extends DiffTrapEvent {
  override def desiredModuleName: String = "DifftestTrapEvent"
  override def fpgaFilterElems: Seq[String] = Seq.empty
}

class NHV50State extends Bundle {
  val arch_event = new DiffArchEvent
  val trap = new NHV50Trap
  val csr = new DiffCSRState
  val xrf = new DiffArchIntRegState
  val frf = new DiffArchFpRegState
  val commit = Vec(8, new DiffInstrCommit(256))
  val vrf = new DiffArchVecRegState
  val irq = new DiffNonRegInterruptPendingEvent
  val lrsc = new DiffLrScEvent
}

class NHV50Dut(width: Int) extends ExtModule {
  val clock = IO(Input(Clock()))
  val reset = IO(Input(Bool()))
  val tx_valid = IO(Output(Bool()))
  val tx_ch = IO(Output(UInt(8.W)))
  val diff = IO(Output(UInt(width.W)))
}

class NHV50Top extends Module with HasDiffTestInterfaces {
  override def cpuName = Some("nhv50")
  // Select upstream's timeout limits for the Nanhu core family.
  DifftestModule.addCppMacro("CPU_XIANGSHAN_NH", 1)
  val state = Wire(new NHV50State)
  val soc = Module(new NHV50Dut(state.getWidth))
  soc.clock := clock
  soc.reset := reset.asBool
  state := soc.diff.asTypeOf(state)

  val uart = IO(new UARTIO)
  uart.out.valid := soc.tx_valid
  uart.out.ch := soc.tx_ch
  uart.in.valid := false.B
  override def connectTopIOs(io: DifftestTopIO): Unit = io.uart <> uart

  // Register the same bundles that define the black-box boundary. The
  // generated JSON is a build output, never an input to this generator.
  val fields = state.elements.toSeq.reverse
  fields.flatMap {
    case (_, lanes: Vec[_]) => lanes.toSeq
    case (_, single) => Seq(single)
  }.foreach { case b: DifftestBundle =>
    DifftestModule(chiselTypeOf(b)) := b
  }

  // Packed SV fields follow Bundle.asUInt (first declared field at the MSB).
  // Derive array dimensions and bit widths from Chisel, including index, valid
  // and coreid. The SV adapter assigns named members, never numeric slices.
  def declaration(d: Data, name: String): String = d match {
    case v: Vec[_] if v.head.isInstanceOf[UInt] =>
      s"logic [${v.length - 1}:0][${v.head.getWidth - 1}:0] $name;"
    case v: Vec[_] => declaration(v.head, s"[${v.length - 1}:0] $name")
    case u: UInt   => s"logic [${u.getWidth - 1}:0] $name;"
    case b: Bundle =>
      val members = b.elements.toSeq.reverse.map { case (n, elem) => declaration(elem, n) }
      s"struct packed {\n${members.mkString("\n")}\n} $name;"
  }
  FileControl.write(Seq(
    "typedef " + declaration(state.commit.head, "nhv50_commit_t"),
    "typedef " + declaration(state, "nhv50_state_t")
  ), "nhv50.svh")
}

object NHV50Main extends App {
  val (options, annotations) = DifftestModule.parseArgs(args)
  val top = ChiselGeneratorAnnotation(() => DifftestModule.top(new NHV50Top))
  (new ChiselStage).execute(options, Seq(top) ++ annotations)
}
