/***************************************************************************************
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

#include "simulator.h"
#include <cstdio>
#include <cstdlib>

#if defined(ENABLE_CHISEL_DB) && __has_include("perfCCT.h")
#include "perfCCT.h"
#endif

static SSimTop *create_gsim_model() {
#ifdef GSIM_MT_MODEL
  static_assert(SSimTop::kMtWorkerCount == EMU_THREAD, "GSIM worker count must match EMU_THREAD");
  char threads[16];
  std::snprintf(threads, sizeof(threads), "%d", EMU_THREAD);
  setenv("GSIM_THREADS", threads, 0);
  setenv("GSIM_MT_EXECUTOR", "dense", 0);
  setenv("GSIM_MT_CPU_AFFINITY", "auto", 0);
  std::fprintf(stderr, "[gsim-mt] generated workers=%d, GSIM_THREADS=%s, executor=%s\n",
               SSimTop::kMtWorkerCount, std::getenv("GSIM_THREADS"), std::getenv("GSIM_MT_EXECUTOR"));
#endif
  return new SSimTop;
}

GsimSim::GsimSim() : dut(create_gsim_model()) {
#ifdef GSIM_HAS_ASSERT_HANDLER
  dut->register_assert(xs_assert_v2);
#endif
}

GsimSim::~GsimSim() {
  delete dut;
}

void GsimSim::single_cycle(const std::function<void()> &memory_tick, const std::function<bool()> &should_dump,
                           const std::function<bool()> &) {
  memory_tick();
  step();
#ifdef CHISEL_DB_GSIM_PERFCCT
  perfcct_gsim_tick();
#endif
  if (should_dump())
    waveform_tick();
  step_uart();
}

void GsimSim::reset_cycle(bool dump) {
  set_reset(1);
  step();
  if (dump)
    waveform_tick();
  set_reset(0);
}

#ifndef GSIM_TRACE_FST
static void warn_waveform_unsupported() {
  static bool warned = false;
  if (!warned) {
    warned = true;
    fprintf(stderr,
            "[gsim] warning: waveform requested, but this emu was built without EMU_TRACE/--trace-fst; waveform APIs "
            "become no-ops\n");
  }
}
#endif

void GsimSim::waveform_init(uint64_t cycles) {
  waveform_init(cycles, create_noop_filename(".fst"));
}

void GsimSim::waveform_init(uint64_t cycles, const char *filename) {
  (void)cycles;
#ifdef GSIM_TRACE_FST
  dut->setWaveformPath(filename);
  dut->enableWaveform();
#else
  (void)filename;
  warn_waveform_unsupported();
#endif
}

void GsimSim::waveform_tick() {
#ifdef GSIM_TRACE_FST
  dut->dump();
#endif
}
