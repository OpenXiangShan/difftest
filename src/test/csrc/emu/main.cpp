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
#include "splitview.h"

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

  // allow assertions only after DUT resets
  common_enable_assert();
  signals_enable_sigterm();

  // main simulation loop
  while (!emu->is_finished()) {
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
#ifndef FUZZER_LIB
  common_splitview_finish();
#endif
  if (signal_num != 0) {
    const int signo = signal_num.load(std::memory_order_acquire);
    common_splitview_finish();
    signals_reraise(signo);
  }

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
