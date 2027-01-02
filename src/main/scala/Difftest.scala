/***************************************************************************************
* Copyright (c) 2020-2023 Institute of Computing Technology, Chinese Academy of Sciences
* Copyright (c) 2020-2021 Peng Cheng Laboratory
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
import chisel3.reflect.DataMirror
import circt.stage.FirtoolOption
import chisel3.util._
import difftest.util.StoreHash
import difftest.common.FileControl
import difftest.gateway.{Gateway, GatewayConfig, GatewayResult}
import difftest.util.{Profile, UArchProbeSchema}

import scala.annotation.tailrec
import scala.collection.mutable.ListBuffer

trait DifftestWithCoreid {
  val coreid = UInt(8.W)
}

trait DifftestWithIndex {
  def idxWidth = 8
  val index = UInt(idxWidth.W)
}

trait DifftestWithStamp {
  val stamp = UInt(16.W)
}

trait DifftestHash

trait DiffTestIsInherited { this: DifftestBundle =>
  def inheritFrom[T <: DifftestBundle](parent: T): Unit = {
    parent.elements.foreach { case (name, data) =>
      require(this.elements.contains(name))
      this.elements(name) := data
    }
  }
}

sealed trait DifftestBundle extends Bundle with DifftestWithCoreid { this: DifftestBaseBundle =>
  def bits: DifftestBaseBundle = this

  // Used to detect the number of cores. Must be used only by one Bundle.
  def isUniqueIdentifier: Boolean = false
  // A desired offset for registers to be compared with the REF in the C++ struct can be specified.
  // Since currently we cannot check the semantic correctness, this should strictly match the REF.
  val desiredRegOffset: Option[Int] = None

  val desiredCppName: String
  def actualCppName: String = if (desiredRegOffset.isDefined) s"regs.$desiredCppName" else desiredCppName
  def desiredModuleName: String = {
    val className = {
      val name = this.getClass.getName.replace("$", ".").replace("Diff", "Difftest")
      if (squashQueue) name.replace("Queue", "") else name
    }
    className.split("\\.").filterNot(_.forall(java.lang.Character.isDigit)).last
  }

  def order: (Int, String) = (desiredRegOffset.getOrElse(999), desiredModuleName)

  def isIndexed: Boolean = this.isInstanceOf[DifftestWithIndex]
  def getIndex: Option[UInt] = {
    this match {
      case b: DifftestWithIndex => Some(b.index)
      case _                    => None
    }
  }

  protected val needFlatten: Boolean = false
  def isFlatten: Boolean = hasAddress && this.needFlatten

  def fpgaFilterElems: Seq[String] = Seq.empty

  // Convert elements into flatten UInt/Vec[UInt]
  private def seqUIntHelper(in: Seq[(String, Data)]): Seq[(String, Seq[UInt])] = {
    in.flatMap { case (s, data) =>
      data match {
        case v: Vec[_] =>
          v.foreach(e => require(e.isInstanceOf[UInt], s"Vec of $e is not supported yet"))
          Some((s, v.asInstanceOf[Vec[UInt]]))
        case u: UInt   => Some((s, Seq(u)))
        case b: Bundle => seqUIntHelper(b.elements.toSeq.reverse).map(x => (s"${s}_${x._1}", x._2))
        case _         => throw new Exception(s"Unsupported data type: ($s, $data)")
      }
    }
  }

  private[difftest] def physicalElementsInSeqUInt: Seq[(String, Seq[UInt])] =
    seqUIntHelper(elements.toSeq.reverse)

  def elementsInSeqUInt: Seq[(String, Seq[UInt])] = physicalElementsInSeqUInt

  // return (name, data_width_aligned, data_seq) for all elements, where width can be 8,16,32,64
  def totalElements: Seq[(String, Int, Seq[UInt])] = {
    elementsInSeqUInt.map { case (name, dataSeq) =>
      val width = dataSeq.map(_.getWidth).distinct
      require(width.length == 1, "should not have different width")
      require(width.head <= 64, s"do not support DifftestBundle element with width (${width.head}) >= 64")
      (name, math.pow(2, math.max(3, log2Ceil(width.head))).toInt, dataSeq)
    }
  }

  // return (name, data_width_aligned, data_seq) for all elements except coreid and index
  def dataElements: Seq[(String, Int, Seq[UInt])] =
    totalElements.filterNot(e => Seq("coreid", "index").contains(e._1))

  def toCppDeclMacro: String = {
    val macroName = s"CONFIG_DIFFTEST_${desiredModuleName.toUpperCase.replace("DIFFTEST", "")}"
    s"#define $macroName"
  }
  def toCppDeclaration(packed: Boolean, aligned: Boolean): String = {
    val cpp = ListBuffer.empty[String]
    val attribute = if (packed) "__attribute__((packed))" else ""
    cpp += s"typedef struct $attribute {"
    for ((name, size, elem) <- dataElements) {
      val isRemoved = isFlatten && Seq("valid", "address").contains(name)
      if (!isRemoved) {
        // Align elem to 8 bytes for bundle enabled to split when Delta
        val elemWidth = if (this.supportsDelta && aligned) deltaElemWidth else size
        val arrayType = s"uint${elemWidth}_t"
        val arrayWidth = if (elem.length == 1) "" else s"[${elem.length}]"
        cpp += f"  $arrayType%-8s $name$arrayWidth;"
      }
    }
    cpp += s"} ${desiredModuleName};"
    cpp.mkString("\n")
  }

  def toTraceDeclaration: String = {
    val cpp = ListBuffer.empty[String]
    cpp += "typedef struct __attribute__((packed)) {"
    totalElements.foreach { case (name, width, data) =>
      val (typeWidth, arrSuffix) = data match {
        case v: Vec[_] => (width, s"[${v.length}]")
        case _         => (width, "")
      }
      cpp += f"  ${s"uint${typeWidth}_t"}%-8s $name$arrSuffix;"
    }
    cpp += s"} ${desiredModuleName.replace("Difftest", "DiffTrace")};"
    cpp.mkString("\n")
  }

  // TODO: this should be implemented using reflection.
  def classArgs: Map[String, Any] = Map()

  // returns a Seq indicating the udpate dependencies. Default: empty
  // Only when one of the dependencies is valid, this bundle is updated.
  val updateDependency: Seq[String] = Seq()

  // returns Bool indicating whether `this` bundle can be squashed with `base`
  def supportsSquash(base: DifftestBundle, maxFused: UInt): Bool = supportsSquashBase
  def supportsSquashBase: Bool = if (hasValid) !getValid else true.B
  // returns a seq of Group name of this bundle, Default: REF
  // Only bundles with same GroupName will affect others' squash state.
  // Some bundle will have several GroupName, such as LoadEvent
  // Optional GroupName: REF / GOLDENMEM / MATRIX
  val squashGroup: Seq[String] = Seq("REF")
  // returns a squashed, right-value Bundle. Default: overriding `base` with `this`
  def squash(base: DifftestBundle): DifftestBundle = this
  def squashQueue: Boolean = false

  // When enable squash, we append valid signal for DifftestBundle
  def genValidBundle(valid: Bool): Valid[DifftestBundle] = {
    val gen = Wire(Valid(chiselTypeOf(this)))
    gen.valid := valid
    gen.bits := this
    gen
  }
  def genValidBundle: Valid[DifftestBundle] = genValidBundle(this.getValid)

  val supportsDelta: Boolean = false
  def isDeltaElem: Boolean = this.isInstanceOf[DiffDeltaElem]
  def deltaElemWidth: Int = dataElements.map(_._2).max
  def deltaIdxWidth: Int = math.max(8, log2Ceil(dataElements.map(_._3.length).sum))

  // Byte align all elements
  def getByteAlignElems(isTrace: Boolean): Seq[(String, Data)] = {
    val gen = if (DataMirror.isWire(this) || DataMirror.isReg(this) || DataMirror.isIO(this)) {
      this
    } else {
      0.U.asTypeOf(this)
    }
    val elems = if (isTrace) {
      gen.totalElements
    } else {
      // Reorder to separate locating and transmitted data
      def locFilter: ((String, Int, Seq[UInt])) => Boolean = { case (name, _, _) =>
        Seq("coreid", "index", "address").contains(name)
      }
      val raw = gen.totalElements.filterNot(this.isFlatten && _._1 == "valid")
      raw.filterNot(locFilter) ++ raw.filter(locFilter)
    }
    elems.flatMap { case (name, width, seq) =>
      seq.map(d => (name, d.asTypeOf(UInt(width.W))))
    }
  }
  def getByteAlignElems: Seq[(String, Data)] = getByteAlignElems(false)
  def getByteAlign(isTrace: Boolean): UInt = MixedVecInit(getByteAlignElems(isTrace).map(_._2)).asUInt
  def getByteAlign: UInt = getByteAlign(false)
  def getByteAlignWidth(isTrace: Boolean): Int = this.getByteAlign(isTrace).getWidth
  def getByteAlignWidth: Int = getByteAlignWidth(false)
  def reverseByteAlign(aligned: UInt, isTrace: Boolean): DifftestBundle = {
    require(aligned.getWidth == this.getByteAlignWidth(isTrace))
    val bundle = WireInit(0.U.asTypeOf(this))
    val byteSeq = aligned.asTypeOf(Vec(aligned.getWidth / 8, UInt(8.W)))
    val elems = bundle.totalElements
      .filterNot(this.isFlatten && _._1 == "valid" && !isTrace)
      .flatMap { case (_, width, seq) =>
        seq.map(d => (d, width / 8))
      }
    elems.zipWithIndex.foreach { case ((data, size), idx) =>
      val offset = elems.map(_._2).take(idx).sum
      data := MixedVecInit(byteSeq.slice(offset, offset + size).toSeq).asUInt
    }
    bundle
  }
}

private[difftest] class DiffDeltaElem(gen: DifftestBundle)
  extends DeltaElem(gen.deltaElemWidth)
  with DifftestBundle
  with DifftestWithIndex {
  def srcGenType: DifftestBundle = gen
  override def idxWidth = gen.deltaIdxWidth
  override val desiredCppName: String = gen.desiredCppName + "_elem"
  override def desiredModuleName: String = gen.desiredModuleName + "Elem"
}

class DiffArchEvent extends ArchEvent with DifftestBundle {
  // DiffArchEvent must be instantiated once for each core.
  override def isUniqueIdentifier: Boolean = true
  override val desiredCppName: String = "event"
}

class DiffUArchProbe[T <: Bundle](override val schema: String)
  extends UArchProbe(schema)
  with DifftestBundle
  with DifftestWithIndex {
  def this(payload: T) = this(UArchProbeSchema.fromBundle(payload).json)

  override val desiredCppName: String = s"uarch_probe_${probeSchema.instanceSuffix}"
  override def desiredModuleName: String = s"DifftestUArchProbe${probeSchema.typeSuffix}"
  override def classArgs: Map[String, Any] = Map("schema" -> schema)
  override val squashGroup: Seq[String] = Seq("UARCH")
  override def supportsSquash(base: DifftestBundle, maxFused: UInt): Bool = !valid

  override private[difftest] def physicalElementsInSeqUInt: Seq[(String, Seq[UInt])] = Seq(
    "valid" -> Seq(valid),
    "uarchId" -> Seq(uarchId),
    "cycleCnt" -> Seq(cycleCnt),
    "data" -> data.toSeq,
    "coreid" -> Seq(coreid),
    "index" -> Seq(index),
  )

  override def elementsInSeqUInt: Seq[(String, Seq[UInt])] = {
    var offset = 0
    val payloadElements = probeSchema.fields.map { field =>
      val elements = data.slice(offset, offset + field.storageCount).toSeq
      offset += field.storageCount
      (field.name, elements)
    }
    Seq(
      "valid" -> Seq(valid),
      "uarchId" -> Seq(uarchId),
      "cycleCnt" -> Seq(cycleCnt),
    ) ++ payloadElements ++ Seq(
      "coreid" -> Seq(coreid),
      "index" -> Seq(index),
    )
  }

  def setPayload(payload: T): Unit = {
    val (payloadSchema, payloadFields) = UArchProbeSchema.payloadData(payload)
    require(
      payloadSchema == probeSchema,
      s"DiffUArchProbe payload schema changed from ${probeSchema.json} to ${payloadSchema.json}",
    )
    val encoded = payloadSchema.fields.zip(payloadFields).flatMap { case (field, elements) =>
      elements.flatMap { element =>
        if (field.width > 64) {
          val packed = element.pad(field.wordsPerElement * 64)
          Seq.tabulate(field.wordsPerElement) { index =>
            packed((index + 1) * 64 - 1, index * 64)
          }
        } else {
          Seq(element)
        }
      }
    }
    require(encoded.length == data.length, "DiffUArchProbe encoded payload size does not match its schema")
    data.zip(encoded).foreach { case (sink, source) =>
      sink := source
    }
  }
}

class DiffInstrCommit(nPhyRegs: Int = 32) extends InstrCommit(nPhyRegs) with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "commit"
  override def fpgaFilterElems: Seq[String] =
    Seq("robIdx", "lqIdx", "sqIdx", "isLoad", "isStore")

  override def supportsSquash(base: DifftestBundle, maxFused: UInt): Bool = {
    val that = base.asInstanceOf[DiffInstrCommit]
    val nextNFused = (nFused +& that.nFused) + 1.U
    !valid || (!skip && (!that.valid || nextNFused <= maxFused) && !special.asUInt.orR)
  }
  override def supportsSquashBase: Bool = {
    !valid || (!skip && !special.asUInt.orR)
  }
  override def squash(base: DifftestBundle): DifftestBundle = {
    val that = base.asInstanceOf[DiffInstrCommit]
    val squashed = WireInit(Mux(valid, this, that))
    squashed.valid := valid || that.valid
    when(valid && that.valid) {
      squashed.nFused := nFused + that.nFused + 1.U
    }
    squashed
  }

  override def classArgs: Map[String, Any] = Map("nPhyRegs" -> nPhyRegs)
}

private[difftest] class DiffCommitData extends CommitData with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "commit_data"
  override def supportsSquashBase: Bool = true.B
}

private[difftest] class DiffVecCommitData extends VecCommitData with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "vec_commit_data"
  override def supportsSquashBase: Bool = true.B
}

class DiffTrapEvent extends TrapEvent with DifftestBundle {
  override val desiredCppName: String = "trap"
  override def fpgaFilterElems: Seq[String] = Seq("code")
  override def supportsSquashBase: Bool = !hasTrap && !hasWFI
}

class DiffCSRState extends CSRState with DifftestBundle {
  override val desiredCppName: String = "csr"
  override val desiredRegOffset: Option[Int] = Some(2)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

class DiffHCSRState extends HCSRState with DifftestBundle {
  override val desiredCppName: String = "hcsr"
  override val desiredRegOffset: Option[Int] = Some(3)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

//class DiffHCSRStateValidate extends DiffHCSRState with DifftestIsValidated

class DiffDebugMode extends DebugModeCSRState with DifftestBundle {
  override val desiredCppName: String = "dmregs"
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

class DiffTriggerCSRState extends TriggerCSRState with DifftestBundle {
  override val desiredCppName: String = "triggercsr"
  override val desiredRegOffset: Option[Int] = Some(7)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

class DiffSSPCSRState extends SSPCSRState with DifftestBundle {
  override val desiredCppName: String = "sspcsr"
  override val desiredRegOffset: Option[Int] = Some(10)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

private[difftest] class DiffArchIntRegState extends ArchIntRegState with DifftestBundle {
  override val desiredCppName: String = "xrf"
  override val desiredRegOffset: Option[Int] = Some(0)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

abstract class DiffArchDelayedUpdate(numRegs: Int)
  extends ArchDelayedUpdate(numRegs)
  with DifftestBundle
  with DifftestWithIndex {
  override def classArgs: Map[String, Any] = Map("numRegs" -> numRegs)
}

class DiffArchIntDelayedUpdate extends DiffArchDelayedUpdate(32) {
  override val desiredCppName: String = "regs_int_delayed"
}

class DiffArchFpDelayedUpdate extends DiffArchDelayedUpdate(32) {
  override val desiredCppName: String = "regs_fp_delayed"
}

private[difftest] class DiffArchFpRegState extends DiffArchIntRegState {
  override val desiredCppName: String = "frf"
  override val desiredRegOffset: Option[Int] = Some(1)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

private[difftest] class DiffArchVecRegState extends ArchVecRegState with DifftestBundle {
  override val desiredCppName: String = "vrf"
  override val desiredRegOffset: Option[Int] = Some(4)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

abstract class DiffArchRenameTable(numRegs: Int, val numPhyRegs: Int)
  extends ArchRenameTable(numRegs, numPhyRegs)
  with DifftestBundle {
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
  override def classArgs: Map[String, Any] = Map("numPhyRegs" -> numPhyRegs)
}

class DiffArchIntRenameTable(numPhyRegs: Int) extends DiffArchRenameTable(32, numPhyRegs) {
  override val desiredCppName: String = "rat_xrf"
}

class DiffArchFpRenameTable(numPhyRegs: Int) extends DiffArchRenameTable(32, numPhyRegs) {
  override val desiredCppName: String = "rat_frf"
}

class DiffArchVecRenameTable(numPhyRegs: Int) extends DiffArchRenameTable(64, numPhyRegs) {
  override val desiredCppName: String = "rat_vrf"
}

abstract class DiffPhyRegState(val numPhyRegs: Int) extends PhyRegState(numPhyRegs) with DifftestBundle {
  override val supportsDelta: Boolean = true
  override def classArgs: Map[String, Any] = Map("numPhyRegs" -> numPhyRegs)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  def archTarget: ArchRegState with DifftestBundle
  def ratTarget: DiffArchRenameTable
  def needRat: Boolean = numPhyRegs != archTarget.numRegs
}

class DiffPhyIntRegState(numPhyRegs: Int) extends DiffPhyRegState(numPhyRegs) {
  override val desiredCppName: String = "pregs_xrf"
  override def archTarget = new DiffArchIntRegState
  override def ratTarget = new DiffArchIntRenameTable(numPhyRegs)
}

class DiffPhyFpRegState(numPhyRegs: Int) extends DiffPhyRegState(numPhyRegs) {
  override val desiredCppName: String = "pregs_frf"
  override def archTarget = new DiffArchFpRegState
  override def ratTarget = new DiffArchFpRenameTable(numPhyRegs)
}

class DiffPhyVecRegState(numPhyRegs: Int) extends DiffPhyRegState(numPhyRegs) {
  override val desiredCppName: String = "pregs_vrf"
  override def archTarget = new DiffArchVecRegState
  override def ratTarget = new DiffArchVecRenameTable(numPhyRegs)
}

class DiffVecCSRState extends VecCSRState with DifftestBundle {
  override val desiredCppName: String = "vcsr"
  override val desiredRegOffset: Option[Int] = Some(5)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

class DiffFpCSRState extends FpCSRState with DifftestBundle {
  override val desiredCppName: String = "fcsr"
  override val desiredRegOffset: Option[Int] = Some(6)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

class DiffMatrixCSRState extends MatrixCSRState with DifftestBundle {
  override val desiredCppName: String = "mcsr"
  override val desiredRegOffset: Option[Int] = Some(8)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

class DiffMcfgState extends McfgState with DifftestBundle {
  override val desiredCppName: String = "mcfg"
  override val desiredRegOffset: Option[Int] = Some(9)
  override val updateDependency: Seq[String] = Seq("commit", "event")
  override val supportsDelta: Boolean = true
}

class DiffSbufferEvent extends SbufferEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "sbuffer"
  override val squashGroup: Seq[String] = Seq("GOLDENMEM")
}

class DiffMatrixStoreEvent(storeBytes: Int = 64)
  extends MatrixStoreEvent(storeBytes)
  with DifftestBundle
  with DifftestWithIndex {
  override val desiredCppName: String = "matrix_store"
  override def classArgs: Map[String, Any] = Map("storeBytes" -> storeBytes)
  override val squashGroup: Seq[String] = Seq("GOLDENMEM")
}

class DiffUncacheMMStoreEvent extends UncacheMMStoreEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "uncache_mm_store"
  override val squashGroup: Seq[String] = Seq("GOLDENMEM")
}

class DiffStoreEvent extends StoreEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "store"
}

private[difftest] class DiffStoreEventQueue extends DiffStoreEvent with DifftestWithStamp with DiffTestIsInherited {
  override val squashQueue: Boolean = true
}

// Internal queue event for accumulating store hashes during squash.
private[difftest] class DiffStoreHashEventQueue
  extends StoreHashEvent
  with DifftestBundle
  with DifftestWithStamp
  with DifftestHash {
  override val desiredCppName: String = "store_hash"
  override val squashQueue: Boolean = true

  override def supportsSquashBase: Bool = true.B
  override def supportsSquash(base: DifftestBundle, maxFused: UInt): Bool = {
    val that = base.asInstanceOf[DiffStoreHashEventQueue]
    !valid || !that.valid || !(record_count +& that.record_count)(record_count.getWidth)
  }

  override def squash(base: DifftestBundle): DifftestBundle = {
    val that = base.asInstanceOf[DiffStoreHashEventQueue]
    val squashed = WireInit(Mux(valid, this, that))
    squashed.valid := valid || that.valid
    when(valid) {
      val seed = Mux(that.valid, that.hash_lo, StoreHash.crc.seed)
      squashed.hash_lo := StoreHash.crc
        .advance(seed, record_count, StoreHash.MaxLanes * StoreHash.MaxRecords) ^ hash_lo
      squashed.record_count := Mux(that.valid, that.record_count, 0.U) + record_count
      squashed.instr_begin := Mux(that.valid, that.instr_begin, instr_begin)
      squashed.stamp := Mux(that.valid, StoreHash.latestStamp(that.stamp, stamp), stamp)
    }
    squashed
  }
}

class DiffLoadEvent extends LoadEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "load"
  override val squashGroup: Seq[String] = Seq("REF", "GOLDENMEM")
}

private[difftest] class DiffLoadEventQueue extends DiffLoadEvent with DifftestWithStamp with DiffTestIsInherited {
  val commitData = UInt(64.W)
  val vecCommitData = Vec(16, UInt(64.W))
  val regWen = Bool()
  val wdest = UInt(8.W)
  val fpwen = Bool()
  val vecwen = Bool()
  val v0wen = Bool()
  override val squashQueue: Boolean = true
}

class DiffAtomicEvent extends AtomicEvent with DifftestBundle {
  override val desiredCppName: String = "atomic"
  override val squashGroup: Seq[String] = Seq("GOLDENMEM")
}

class DiffCMOInvalEvent extends CMOInvalEvent with DifftestBundle {
  override val desiredCppName: String = "cmo_inval"
  // Flush pending REF commits and memory events before forwarding CBO.INVAL.
  override val squashGroup: Seq[String] = Seq("REF", "GOLDENMEM")
}

class DiffL1TLBEvent extends L1TLBEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "l1tlb"
  override val squashGroup: Seq[String] = Seq("GOLDENMEM")
  // TODO: currently we assume it can be dropped
  override def supportsSquashBase: Bool = true.B
}

class DiffL2TLBEvent extends L2TLBEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "l2tlb"
  override val squashGroup: Seq[String] = Seq("GOLDENMEM")
  // TODO: currently we assume it can be dropped
  override def supportsSquashBase: Bool = true.B
}

class DiffRefillEvent extends RefillEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "refill"
  override val squashGroup: Seq[String] = Seq("GOLDENMEM")
  // TODO: currently we assume it can be dropped
  override def supportsSquashBase: Bool = true.B
}

class DiffLrScEvent extends ScEvent with DifftestBundle {
  override val desiredCppName: String = "lrsc"
}

class DiffRunaheadEvent extends RunaheadEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "runahead"
}

class DiffRunaheadCommitEvent extends RunaheadCommitEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "runahead_commit"
}

class DiffRunaheadRedirectEvent extends RunaheadRedirectEvent with DifftestBundle {
  override val desiredCppName: String = "runahead_redirect"
}

class DiffNonRegInterruptPendingEvent extends NonRegInterruptPendingEvent with DifftestBundle {
  override val desiredCppName: String = "non_reg_interrupt_pending"
}

class DiffMhpmeventOverflowEvent extends MhpmeventOverflowEvent with DifftestBundle {
  override val desiredCppName: String = "mhpmevent_overflow"
}

class DiffCriticalErrorEvent extends CriticalErrorEvent with DifftestBundle {
  override val desiredCppName: String = "critical_error"
}

class DiffSyncAIAEvent extends AIAEvent with DifftestBundle {
  override val desiredCppName: String = "sync_aia"
}

class DiffSyncCustomMflushpwrEvent extends SyncCustomMflushpwrEvent with DifftestBundle {
  override val desiredCppName: String = "sync_custom_mflushpwr"
}

class DiffAmuCtrlEvent extends AmuCtrlEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "amu_ctrl"

  override val squashGroup: Seq[String] = Seq("REF", "MATRIX")
}

class DiffAmuWritebackEvent(nBanks: Int = 8, wordsPerBank: Int = 4, hasMask: Boolean = true, addrBits: Int = 8)
  extends AmuWritebackEvent(nBanks, wordsPerBank, hasMask, addrBits)
  with DifftestBundle
  with DifftestWithIndex {
  override val desiredCppName: String = "amu_writeback"

  override def classArgs: Map[String, Any] =
    Map("nBanks" -> nBanks, "wordsPerBank" -> wordsPerBank, "hasMask" -> hasMask, "addrBits" -> addrBits)

  override val squashGroup: Seq[String] = Seq("MATRIX")
}

class DiffAmuWritebackBlock(wordsPerWrite: Int, addrBits: Int = 8)
  extends AmuWritebackBlock(wordsPerWrite, addrBits)
  with DifftestBundle {
  override val desiredCppName: String = "amu_writeback_block"
  override def classArgs: Map[String, Any] = Map("wordsPerWrite" -> wordsPerWrite, "addrBits" -> addrBits)
  override val squashGroup: Seq[String] = Seq("MATRIX")
}

class DiffAmuFinishEvent extends AmuFinishEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "amu_finish"

  override val squashGroup: Seq[String] = Seq("MATRIX")
}

class DiffAmuHashEvent extends AmuHashFinishEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "amu_hash_finish"

  override val squashGroup: Seq[String] = Seq("MATRIX")
}

class DiffMsyncEvent extends MsyncEvent with DifftestBundle with DifftestWithIndex {
  override val desiredCppName: String = "msync"

  override val squashGroup: Seq[String] = Seq("REF", "MATRIX")
}

private[difftest] class DiffTraceInfo(config: GatewayConfig) extends TraceInfo with DifftestBundle {
  override val desiredCppName: String = "trace_info"

  override val squashGroup: Seq[String] = Seq("REF", "GOLDENMEM", "MATRIX")
  override def supportsSquash(base: DifftestBundle, maxFused: UInt): Bool = {
    val that = base.asInstanceOf[DiffTraceInfo]
    !valid || !that.valid || (trace_size +& that.trace_size <= config.replaySize.U)
  }
  override def supportsSquashBase: Bool = true.B

  override def squash(base: DifftestBundle): DifftestBundle = {
    val that = base.asInstanceOf[DiffTraceInfo]
    val squashed = WireInit(Mux(valid, this, that))
    squashed.valid := valid || that.valid
    when(valid && that.valid) {
      squashed.trace_head := that.trace_head
      squashed.trace_size := trace_size + that.trace_size
    }
    squashed
  }
}

private[difftest] class DiffDeltaInfo extends DeltaInfo with DifftestBundle {
  override val desiredCppName: String = "delta_info"
}

trait DifftestModule[T <: DifftestBundle] {
  val io: T
}

object DifftestModule {
  private val enabled = true
  private val interfaces = ListBuffer.empty[(DifftestBundle, Int)]
  private val cppExtModules = ListBuffer.empty[(String, String)]
  private val cppExtHeaders = ListBuffer.empty[String]
  private val cppDPICModules = ListBuffer.empty[(String, String)]
  private val cppDPICHeaders = ListBuffer.empty[String]
  private val nameExcludes = ListBuffer.empty[String]
  private val cmdConfigs = ListBuffer.empty[String]
  private val extraCppMacros = scala.collection.mutable.LinkedHashSet.empty[String]

  def isFPGA: Boolean = Gateway.isFPGA

  // Some FIRTOOL options are customized for DiffTest
  def parseArgs(args: Array[String]): (Array[String], Seq[FirtoolOption]) = {
    cmdConfigs ++= args
    @tailrec
    def nextOption(args: Array[String], list: List[String]): Array[String] = {
      list match {
        case Nil => args
        case "--difftest-config" :: config :: tail =>
          Gateway.setConfig(config)
          nextOption(args.patch(args.indexOf("--difftest-config"), Nil, 2), tail)
        case "--difftest-exclude" :: names :: tail =>
          nameExcludes ++= names.split(",").map(_.trim)
          nextOption(args.patch(args.indexOf("--difftest-exclude"), Nil, 2), tail)
        case _ :: tail => nextOption(args, tail)
      }
    }

    val (chiselArgs, options) = difftest.Coverage.parseArgs(args)
    (nextOption(chiselArgs, args.toList), options)
  }

  def apply[T <: DifftestBundle](
    gen: T,
    dontCare: Boolean = false,
    delay: Int = 0,
  ): T = {
    val difftest: T = Wire(gen)
    difftest match {
      case probe: DiffUArchProbe[_] =>
        probe.uarchId := 0.U
        probe.cycleCnt := 0.U
        probe.index := 0.U
      case _ =>
    }
    val isExcluded = nameExcludes.exists(ex => gen.desiredModuleName.contains(ex))
    if (enabled && !isExcluded) {
      Gateway(gen, delay) := difftest
      interfaces.append((gen, delay))
    }
    if (dontCare) {
      difftest := DontCare
      difftest.bits.getValidOption.foreach(_ := false.B)
    }
    difftest
  }

  def applyVec[T <: DifftestBundle](
    gens: Seq[T],
    dontCare: Boolean = false,
    delay: Int = 0,
  ): Seq[T] = {
    require(gens.nonEmpty, "DifftestModule.applyVec requires at least one lane")
    gens.map(gen => apply(gen, dontCare, delay))
  }

  def get_current_interfaces(): Seq[(DifftestBundle, Int)] = interfaces.toSeq

  def get_command_configs(): Seq[String] = cmdConfigs.toSeq

  def addCppMacro(name: String, value: BigInt): Unit = {
    extraCppMacros += s"$name $value"
  }

  def collect(cpu: String): GatewayResult = {
    val gateway = Gateway.collect()
    generateCppHeader(
      cpu,
      gateway.instances,
      gateway.cppMacros,
      gateway.structPacked.getOrElse(false),
      gateway.structAligned.getOrElse(false),
    )
    if (cppDPICModules.nonEmpty) {
      generateCppDPICModules()
    }
    if (gateway.cppExtModule.getOrElse(false)) {
      generateCppExtModules()
    }
    generateVerilogHeader(cpu, gateway.vMacros)
    Profile.generateJson(cpu, cmdConfigs.toSeq, interfaces.toSeq)
    gateway
  }

  def top[T <: RawModule with HasDiffTestInterfaces](cpuGen: => T, modPrefix: Option[String]): SimTop[T] =
    new SimTop(cpuGen, modPrefix)

  def top[T <: RawModule with HasDiffTestInterfaces](cpuGen: => T): SimTop[T] = top[T](cpuGen, None)

  def fpgaTop[T <: RawModule with HasDiffTestInterfaces](
    cpuGen: => T,
    modPrefix: Option[String] = None,
  ): difftest.fpga.FpgaTop[T] =
    new difftest.fpga.FpgaTop(cpuGen, modPrefix, isFPGA)

  def generateSvhInterface(instances: Seq[DifftestBundle], numCores: Int): Unit = {
    // generate interface by jsonProfile, single-core interface will be copied numCore times
    val difftestSvh = ListBuffer.empty[String]
    val core_if_len = instances.length / numCores
    val gateway_args = instances.zipWithIndex.map { case (b, idx) =>
      val typeString = s"logic [${b.getWidth - 1}: 0]"
      val argName = s"gateway_$idx"
      (typeString, argName)
    }
    val core_args = gateway_args.take(core_if_len)
    def getInterface(args: Seq[(String, String)]): String = {
      args.map { case (t, name) => s"$t $name;" }.mkString("\n")
    }
    def getModPort(args: Seq[(String, String)]): String = {
      args.map(_._2).mkString(", ")
    }
    val if_assigns = Seq
      .tabulate(numCores) { coreid =>
        val offset = coreid * core_if_len
        Seq.tabulate(core_if_len) { idx =>
          s"assign gateway_out.gateway_${offset + idx} = core_in[$coreid].gateway_$idx;"
        }
      }
      .flatten
      .mkString("\n")
    difftestSvh +=
      s"""|interface core_if;
          |${getInterface(core_args)}
          |modport in (input ${getModPort(core_args)});
          |modport out (output ${getModPort(core_args)});
          |endinterface
          |
          |interface gateway_if;
          |${getInterface(gateway_args)}
          |modport in (input ${getModPort(gateway_args)});
          |modport out (output ${getModPort(gateway_args)});
          |endinterface
          |
          |module CoreToGateway (
          |  gateway_if.out gateway_out,
          |  core_if.in core_in[$numCores]
          |);
          |$if_assigns
          |endmodule""".stripMargin
    FileControl.write(difftestSvh, "gateway_interface.svh")
  }

  def generateCppHeader(
    cpu: String,
    instances: Seq[DifftestBundle],
    macros: Seq[String],
    structPacked: Boolean,
    structAligned: Boolean,
  ): Unit = {
    val difftestCpp = ListBuffer.empty[String]
    difftestCpp += "#ifndef __DIFFTEST_STATE_H__"
    difftestCpp += "#define __DIFFTEST_STATE_H__"
    difftestCpp += ""
    difftestCpp += "#include <cstdint>"
    difftestCpp += ""

    (macros ++ extraCppMacros.toSeq).distinct.foreach(m => difftestCpp += s"#define $m")
    difftestCpp += ""

    val cpu_s = cpu.replace("-", "_").replace(" ", "").toUpperCase
    difftestCpp += s"#define CPU_$cpu_s"
    difftestCpp += ""

    val numCores = instances.count(_.isUniqueIdentifier)
    if (instances.nonEmpty) {
      difftestCpp +=
        s"""
           |#ifndef NUM_CORES
           |#define NUM_CORES $numCores
           |#endif
           |""".stripMargin
    }

    val uniqBundles = instances.groupBy(_.desiredModuleName)
    // Create cpp declaration for each bundle type
    uniqBundles.values
      .foreach(bundles => {
        val bundleType = bundles.head
        difftestCpp += bundleType.toCppDeclMacro
        val macroName = bundleType.desiredCppName.toUpperCase
        if (bundleType.isInstanceOf[DifftestWithIndex]) {
          val configWidthName = s"CONFIG_DIFF_${macroName}_WIDTH"
          require(bundles.length % numCores == 0, s"Cores seem to have different # of $macroName")
          difftestCpp += s"#define $configWidthName ${bundles.length / numCores}"
        }
        if (bundleType.isFlatten) {
          val configWidthName = s"CONFIG_DIFF_${macroName}_WIDTH"
          difftestCpp += s"#define $configWidthName ${bundleType.bits.getNumElements}"
        }
        if (bundleType.desiredCppName == "matrix_store") {
          val storeBytes = bundleType.asInstanceOf[MatrixStoreEvent].storeBytes
          require(
            bundles.forall(_.asInstanceOf[MatrixStoreEvent].storeBytes == storeBytes),
            "MatrixStoreEvent instances must share the same store width",
          )
          difftestCpp += s"#define CONFIG_DIFF_MATRIX_STORE_BYTES $storeBytes"
        }
        if (bundleType.desiredCppName == "amu_writeback") {
          val amuFinish = bundleType.asInstanceOf[AmuWritebackEvent]
          require(
            bundles.forall { bundle =>
              val event = bundle.asInstanceOf[AmuWritebackEvent]
              event.nBanks == amuFinish.nBanks && event.wordsPerBank == amuFinish.wordsPerBank &&
              event.hasMask == amuFinish.hasMask
            },
            "AmuWritebackEvent instances must share the same bank and mask layout",
          )
          val amuBanks = amuFinish.nBanks
          val amuWordBits = amuFinish.data.head.getWidth
          require(
            amuFinish.data.length % amuBanks == 0,
            "AmuWritebackEvent.data length should be divisible by bank count",
          )
          val amuWordsPerBank = amuFinish.data.length / amuBanks
          difftestCpp += s"#define CONFIG_DIFF_AMU_WRITEBACK_BANKS $amuBanks"
          difftestCpp += s"#define CONFIG_DIFF_AMU_WRITEBACK_WORDS_PER_BANK $amuWordsPerBank"
          difftestCpp += s"#define CONFIG_DIFF_AMU_WRITEBACK_WORD_BITS $amuWordBits"
          difftestCpp += s"#define CONFIG_DIFF_AMU_BANK_WIDTH ${amuWordsPerBank * amuWordBits}"
          if (!amuFinish.hasMask) difftestCpp += "#define CONFIG_DIFF_AMU_WRITEBACK_NO_MASK"
        }
        difftestCpp += bundleType.toCppDeclaration(structPacked, structAligned)
        difftestCpp += ""
      })

    // create top-level difftest struct
    def toCppField(className: String, cppInstances: Seq[DifftestBundle]): String = {
      val bundleType = cppInstances.head
      val instanceName = bundleType.desiredCppName
      val cppIsArray = bundleType.isInstanceOf[DifftestWithIndex] || bundleType.isFlatten
      val nInstances = cppInstances.length
      val instanceCount = if (bundleType.isFlatten) bundleType.bits.getNumElements else nInstances / numCores
      require(nInstances % numCores == 0, s"Cores seem to have different # of $instanceName")
      require(cppIsArray || nInstances == numCores, s"# of $instanceName should not be $nInstances")
      val arrayWidth = if (cppIsArray) s"[$instanceCount]" else ""
      f"$className%-30s $instanceName$arrayWidth"
    }
    val (regStateBundles, eventBundles) = uniqBundles.toSeq.partition(_._2.head.desiredRegOffset.isDefined)
    // create DiffTestRegState
    difftestCpp += "typedef struct {"
    for ((className, cppInstances) <- regStateBundles.sortBy(_._2.head.desiredRegOffset.get)) {
      difftestCpp += f"  ${toCppField(className, cppInstances)};"
    }
    difftestCpp += "} DiffTestRegState;"
    difftestCpp += ""
    // create DiffTestState (RegState + others)
    difftestCpp += "typedef struct {"
    difftestCpp += "  DiffTestRegState regs;"
    for ((className, cppInstances) <- eventBundles.sortBy(_._2.head.desiredModuleName)) {
      difftestCpp += f"  ${toCppField(className, cppInstances)};"
    }
    difftestCpp += "} DiffTestState;"
    difftestCpp += ""

    difftestCpp +=
      s"""
         |class DiffStateBuffer {
         |public:
         |  virtual ~DiffStateBuffer() {}
         |  virtual DiffTestState* get(int zone, int index) = 0;
         |  virtual DiffTestState* next() = 0;
         |  virtual void switch_zone() = 0;
         |};
         |
         |extern DiffStateBuffer** diffstate_buffer;
         |
         |extern void diffstate_buffer_init();
         |extern void diffstate_buffer_free();
         |""".stripMargin
    difftestCpp +=
      s"""
         |#ifdef CONFIG_DIFFTEST_PERFCNT
         |void diffstate_perfcnt_init();
         |void diffstate_perfcnt_finish(long long msec);
         |#endif // CONFIG_DIFFTEST_PERFCNT
         |""".stripMargin
    difftestCpp +=
      s"""
         |#ifdef CONFIG_DIFFTEST_QUERY
         |void difftest_query_init();
         |void difftest_query_step();
         |void difftest_query_finish();
         |#endif // CONFIG_DIFFTEST_QUERY
         |""".stripMargin
    difftestCpp += "#endif // __DIFFTEST_STATE_H__"
    difftestCpp += ""
    FileControl.write(difftestCpp, "difftest-state.h")
  }

  def createCppExtModule(name: String, func: String, header: Option[String]): Unit = {
    // generate external modules only once
    if (!cppExtModules.exists(_._1 == name)) {
      cppExtModules += ((name, func))
      // Some cpp external module may have header dependency
      if (header.isDefined && !cppExtHeaders.contains(header.get)) {
        cppExtHeaders += header.get
      }
    }
  }
  def createCppExtModule(name: String, func: String): Unit = createCppExtModule(name, func, None)

  def createCppDPICModule(name: String, func: String, header: Option[String]): Unit = {
    if (!cppDPICModules.exists(_._1 == name)) {
      cppDPICModules += ((name, func))
      if (header.isDefined && !cppDPICHeaders.contains(header.get)) {
        cppDPICHeaders += header.get
      }
    }
  }
  def createCppDPICModule(name: String, func: String): Unit = createCppDPICModule(name, func, None)

  def generateCppDPICModules(): Unit = {
    val difftestCppDPICs = ListBuffer.empty[String]
    difftestCppDPICs += "#include <cstdint>"
    cppDPICHeaders.foreach(h => difftestCppDPICs += s"#include $h")
    cppDPICModules.foreach(m => difftestCppDPICs += m._2)
    FileControl.write(difftestCppDPICs, "difftest-dpic-ext.cpp")
  }

  def generateCppExtModules(): Unit = {
    val difftestCppExts = ListBuffer.empty[String]
    difftestCppExts += "#ifdef GSIM"
    difftestCppExts += "#include <cstdint>"
    difftestCppExts += "#include \"SimTop.h\""
    cppExtHeaders.foreach(h => difftestCppExts += s"#include $h")
    cppExtModules.foreach(m => difftestCppExts += m._2)
    difftestCppExts += "#endif // GSIM"
    FileControl.write(difftestCppExts, "difftest-extmodule.cpp")
  }
  def generateVerilogHeader(cpu: String, macros: Seq[String]): Unit = {
    val difftestV = ListBuffer.empty[String]
    macros.foreach(m => difftestV += s"`define $m")
    val cpu_s = cpu.replace("-", "_").replace(" ", "").toUpperCase
    difftestV += s"`define CPU_$cpu_s"
    FileControl.write(difftestV, "DifftestMacros.svh")
  }
}
