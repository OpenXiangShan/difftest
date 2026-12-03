package difftest

import difftest.gateway.GatewayConfig
import difftest.util.DifftestProfile

/** Generate real bundle declarations without elaborating any hardware or DPI. */
object EmbeddedHeaderMain extends App {
  require(args.length == 1, "expected the embedded profile JSON path")
  val profile = DifftestProfile.fromJson(args(0))
  require(profile.numCores == 1 && profile.cmdConfigs == Seq("U"))
  val bundles = profile.bundles.map(_.toBundle)
  DifftestModule.generateCppHeader(
    profile.cpu,
    bundles,
    GatewayConfig(softArchUpdate = true).cppMacros,
    structPacked = false,
    structAligned = false,
  )
}
