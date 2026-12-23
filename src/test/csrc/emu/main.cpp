/***************************************************************************************
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
* Copyright (c) 2020-2022 Peng Cheng Laboratory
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

#include "common.h"
#include "dut.h"
#include "emu.h"
#ifdef GRHSIM
#include <atomic>
#include <csignal>
#endif

#ifdef FUZZER_LIB

extern "C" int sim_main(int argc, const char **argv);
int sim_main(int argc, const char *argv[]) {
  optind = 1;

  stats.reset();

#else
int main(int argc, const char *argv[]) {
#endif // FUZZER_LIB
  common_init_without_assertion(argv[0]);

  // initialize the design-under-test (DUT)
  auto emu = new Emulator(argc, argv);

#ifdef GRHSIM
  // A process-group SIGTERM can reach multiple model threads. Only the host
  // may tear down DiffTest, after the current evaluation has completed.
  static std::atomic_flag terminate_requested = ATOMIC_FLAG_INIT;
  terminate_requested.clear(std::memory_order_relaxed);
  auto previous_sigterm =
      std::signal(SIGTERM, [](int) { terminate_requested.test_and_set(std::memory_order_relaxed); });
#endif

  // allow assertions only after DUT resets
  common_enable_assert();

  // main simulation loop
  while (!emu->is_finished()) {
#ifdef GRHSIM
    if (terminate_requested.test(std::memory_order_relaxed))
      signal_num = SIGTERM;
#endif
    emu->tick();
  }
  bool is_good = emu->is_good();
  is_good &= emu->flush_coverage();
  delete emu;

#ifdef FUZZER_LIB
  stats.accumulate();
#endif
  stats.display();

  common_finish();
#ifdef GRHSIM
  std::signal(SIGTERM, previous_sigterm);
  if (terminate_requested.test(std::memory_order_relaxed))
    std::raise(SIGTERM);
#endif

#if defined(FUZZING) && !defined(FUZZER_LIB)
  if (!is_good) {
    volatile uint64_t *ptr = 0;
    uint64_t a = *ptr;
  }
  return 0;
#else
#ifdef FUZZER_LIB
  return !is_good || stats.exit_code == SimExitCode::unknown;
#else
  return !is_good;
#endif // FUZZER_LIB
#endif // FUZZING && !FUZZER_LIB
}
