/***************************************************************************************
 * Copyright (c) 2025 Beijing Institute of Open Source Chip (BOSC)
 * Copyright (c) 2025 Institute of Computing Technology, Chinese Academy of Sciences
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

package difftest.preprocess

import chisel3._
import chisel3.util._
import difftest._
import difftest.gateway.GatewayConfig
import difftest.util.PipelineConnect

object Preprocess {
  def apply(
    bundles: DecoupledIO[MixedVec[DifftestBundle]],
    config: GatewayConfig,
  ): DecoupledIO[MixedVec[DifftestBundle]] = {
    val module = Module(new PreprocessEndpoint(chiselTypeOf(bundles.bits).toSeq, config))
    module.in <> bundles
    module.out
  }

  def getArchRegs(bundles: Seq[DifftestBundle], isHardware: Boolean): Seq[ArchRegState with DifftestBundle] = {
    bundles.collect { case p: DiffPhyRegState => p }
      .groupBy(_.desiredCppName)
      .flatMap { case (name, pregs) =>
        val archTarget = pregs.head.archTarget
        val ratTarget = pregs.head.ratTarget
        require(!bundles.exists(_.isInstanceOf[archTarget.type]))
        if (isHardware) {
          val needRat = pregs.head.needRat
          val rats = bundles.collect {
            case rat: DiffArchRenameTable if rat.desiredCppName == ratTarget.desiredCppName => rat
          }
          require((needRat && rats.length == pregs.length) || (!needRat && rats.isEmpty))
          pregs.zipWithIndex.map { case (preg, idx) =>
            val archReg = Wire(archTarget)
            archReg.coreid := preg.coreid
            if (needRat) {
              val rat = rats(idx)
              require(rat.numPhyRegs == preg.numPhyRegs)
              archReg.value.zipWithIndex.foreach { case (data, vid) =>
                data := preg.value(rat.value(vid))
              }
            } else {
              archReg.value := preg.value
            }
            archReg
          }
        } else {
          Seq.fill(pregs.length)(archTarget)
        }
      }
      .toSeq
  }
  // Replace PhyReg + Rename with ArchReg + CommitData/VecCommitData
  def replaceRegs(bundles: Seq[DifftestBundle], valid: Bool = true.B): Seq[DifftestBundle] = {
    def getBundle[T <: DifftestBundle](name: String): Seq[T] =
      bundles.filter(_.desiredCppName == name).asInstanceOf[Seq[T]]

    val numCores = bundles.count(_.isUniqueIdentifier)
    val archRegs = getArchRegs(bundles, true)
    val maskRats = bundles.collect { case m: DiffMaskRenameTableState => m }
    val mrfs = bundles.collect { case m: DiffMaskRegState => m }
    val mergedArchRegs = if (maskRats.nonEmpty || mrfs.nonEmpty) {
      require(numCores == 1, "Mask architectural preprocessing currently supports exactly one core")
      require(maskRats.size == 1 && mrfs.size == 1, "Mask preprocessing requires one Mask RAT and one MRF")
      require(archRegs.count(_.isInstanceOf[DiffArchVecRegState]) == 1,
        "Mask preprocessing requires physical vector state and its rename table")
      mergeMaskVecArchRegs(archRegs, maskRats.head, mrfs.head, valid)
    } else {
      archRegs
    }

    val commits = getBundle[DiffInstrCommit]("commit")
    val phyInts = getBundle[DiffPhyIntRegState]("pregs_xrf")
    val phyFps = getBundle[DiffPhyFpRegState]("pregs_frf")
    val phyVecs = getBundle[DiffPhyVecRegState]("pregs_vrf")
    val commitDatas = commits.zipWithIndex.flatMap { case (c, idx) =>
      val coreID = idx / (commits.length / numCores)
      val intData = phyInts(coreID).value(c.wpdest)
      val fpData = if (phyFps.nonEmpty) phyFps(coreID).value(c.wpdest) else 0.U
      val cd = Wire(new DiffCommitData)
      cd.coreid := c.coreid
      cd.index := c.index
      cd.valid := c.valid && (c.rfwen || c.fpwen)
      cd.data := Mux(c.fpwen, fpData, intData)
      // Also skip vec_commit_data (used in vec_load check) for single core
      val vcd = Option.when(phyVecs.nonEmpty && numCores > 1) {
        val gen = Wire(new DiffVecCommitData)
        gen.coreid := c.coreid
        gen.index := c.index
        gen.valid := c.valid && (c.v0wen || c.vecwen)
        gen.data := c.otherwpdest.map { wpdest =>
          phyVecs(coreID).value(wpdest)
        }
        gen
      }
      Seq(cd) ++ vcd.toSeq
    }

    bundles.filterNot(b => Seq("pregs_", "rat_").exists(s => b.desiredCppName.contains(s))) ++ mergedArchRegs ++ commitDatas
  }

  private def mergeMaskVecArchRegs(
    archRegs: Seq[ArchRegState with DifftestBundle],
    maskRat: DiffMaskRenameTableState,
    mrf: DiffMaskRegState,
    valid: Bool,
  ): Seq[ArchRegState with DifftestBundle] = {
    val rowWidth = mrf.value.head.getWidth
    require(rowWidth == 16, "Mask preprocessing requires the current 128-bit vector/16-bit row layout")
    require(mrf.value.size >= 8 && mrf.value.size % 8 == 0 && mrf.value.size <= 65536,
      "Mask preprocessing requires complete eight-row groups addressable by a 16-bit ptag")

    archRegs.map {
      case vrf: DiffArchVecRegState =>
        val merged = Wire(new DiffArchVecRegState)
        merged.coreid := vrf.coreid
        when(valid) {
          assert(maskRat.coreid === vrf.coreid && mrf.coreid === vrf.coreid,
            "Mask preprocessing endpoint coreids do not match")
        }
        for (i <- 0 until 32) {
          val vectorValid = maskRat.vmst(i)(0)
          val rows = 1.U(4.W) << maskRat.ilmul(i)
          when(valid) {
            assert(maskRat.vmst(i).orR, "Mask preprocessing observed an illegal VMST state")
            when(!vectorValid) {
              assert((maskRat.ptag(i) +& rows) <= mrf.value.size.U,
                "Mask preprocessing physical row range is out of bounds")
            }
          }
          val rowData = (0 until 8).map(r => mrf.value(maskRat.ptag(i) + r.U))
          // Decode the real HW FillInterleaved layout; unused architectural bits are agnostic ones.
          val maskValue = MuxLookup(Cat(maskRat.ilmul(i), maskRat.dsew(i)), Fill(128, true.B))(
            (0 to 3).flatMap { ilmul =>
              (0 to 3).map { dsew =>
                val bitsPerRow = rowWidth >> dsew
                val chunks = rowData.take(1 << ilmul).map { row =>
                  Cat((0 until bitsPerRow).reverse.map(bit => row(bit << dsew)))
                }
                val packed = Cat(chunks.reverse)
                val width = (1 << ilmul) * bitsPerRow
                val full = if (width == 128) packed else Cat(Fill(128 - width, true.B), packed)
                Cat(ilmul.U(2.W), dsew.U(2.W)) -> full
              }
            }
          )
          // Both keeps VRF as in the source; the disabled source equality check is not restored.
          merged.value(2 * i) := Mux(vectorValid, vrf.value(2 * i), maskValue(63, 0))
          merged.value(2 * i + 1) := Mux(vectorValid, vrf.value(2 * i + 1), maskValue(127, 64))
        }
        merged
      case other => other
    }
  }
}

class PreprocessEndpoint(bundles: Seq[DifftestBundle], config: GatewayConfig) extends Module {
  private val hasMask = bundles.exists(b => b.isInstanceOf[DiffMaskRegState] || b.isInstanceOf[DiffMaskRenameTableState])
  require(!hasMask || (!config.softArchUpdate && bundles.exists(_.desiredCppName == "pregs_xrf")),
    "Mask endpoints require hardware architectural preprocessing with physical integer state")
  val in = IO(Flipped(Decoupled(MixedVec(bundles))))
  val pipelined = Wire(Decoupled(MixedVec(bundles)))
  PipelineConnect(in, pipelined, pipelined.fire)

  val replaceReg = if (!config.softArchUpdate && pipelined.bits.exists(_.desiredCppName == "pregs_xrf")) {
    // extract ArchReg in Hardware
    Preprocess.replaceRegs(pipelined.bits, pipelined.valid)
  } else {
    pipelined.bits
  }

  // LoadEvent will not be checked when single-core
  val skipLoad = if (replaceReg.count(_.isUniqueIdentifier) == 1) {
    replaceReg.filterNot(_.desiredCppName == "load")
  } else {
    replaceReg
  }

  val preprocessed = MixedVecInit(skipLoad.toSeq)
  val out = IO(Decoupled(chiselTypeOf(preprocessed)))
  pipelined.ready := out.ready
  out.valid := pipelined.valid
  out.bits := preprocessed
}
