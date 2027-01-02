/***************************************************************************************
* Copyright (c) 2025-2026 Institute of Computing Technology, Chinese Academy of Sciences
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

#ifdef EMU_THREAD
#include <verilated_threads.h>
#endif

#include "simulator.h"
#include <cerrno>
#include <cstdlib>

VerilatorSim::VerilatorSim() : dut(new VSimTop) {}

#if VM_COVERAGE == 1
void VerilatorSim::save_coverage() const {
  const char *path = create_noop_filename(".coverage.dat");
  Info("dump coverage data to %s...\n", path);
  Verilated::threadContextp()->coveragep()->write(path);
}
#endif

VerilatorSim::~VerilatorSim() {
#if VM_TRACE == 1
  if (waveform) {
    delete waveform;
    waveform = nullptr;
  }
#endif

#ifdef VM_SAVABLE
  if (snapshot_slot) {
    delete[] snapshot_slot;
    snapshot_slot = nullptr;
  }
#endif // VM_SAVABLE

  delete dut;
}

void VerilatorSim::configure_clocks(uint32_t core_half_period, uint32_t accelerator_half_period) {
#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
  core_clock_half_period = core_half_period;
  accelerator_clock_half_period = accelerator_half_period;
  set_accelerator_clock(0);
#endif // CONFIG_HAS_ACCELERATOR_CLOCK
#ifdef CONFIG_HAS_SOC_ASYNC_CLOCK
  constexpr unsigned long kMaxSocClockDiv = 100000;
  if (const char *env_div = getenv("DIFFTEST_SOC_CLOCK_DIV")) {
    errno = 0;
    char *endptr = nullptr;
    unsigned long parsed = strtoul(env_div, &endptr, 10);
    if (errno == 0 && env_div[0] >= '0' && env_div[0] <= '9' && endptr != env_div && *endptr == '\0' && parsed >= 1 &&
        parsed <= kMaxSocClockDiv) {
      soc_clock_div = static_cast<uint32_t>(parsed);
    } else {
      printf("Invalid DIFFTEST_SOC_CLOCK_DIV='%s'; expected integer in [1, %lu]\n", env_div, kMaxSocClockDiv);
      assert(0);
    }
  }
  soc_clock_phase = 0;
  soc_clock_level = 0;
  set_soc_async_clock(0);
#endif // CONFIG_HAS_SOC_ASYNC_CLOCK
#if defined(CONFIG_HAS_ACCELERATOR_CLOCK) || defined(CONFIG_HAS_SOC_ASYNC_CLOCK)
  set_clock(0);
  step();
#endif // CONFIG_HAS_ACCELERATOR_CLOCK || CONFIG_HAS_SOC_ASYNC_CLOCK
}

bool VerilatorSim::half_cycle(unsigned core_clock_level) {
#ifdef CONFIG_HAS_SOC_ASYNC_CLOCK
  const bool soc_clock_toggled = ++soc_clock_phase >= soc_clock_div;
  if (soc_clock_toggled) {
    soc_clock_phase = 0;
    soc_clock_level ^= 1;
  }
  const bool uart_posedge = soc_clock_toggled && soc_clock_level == 1;
#else
  const bool uart_posedge = core_clock_level == 1;
#endif // CONFIG_HAS_SOC_ASYNC_CLOCK
#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
  accelerator_clock_phase += core_clock_half_period;
  while (accelerator_clock_phase >= accelerator_clock_half_period) {
    accelerator_clock_phase -= accelerator_clock_half_period;
    accelerator_clock_level ^= 1;
    set_accelerator_clock(accelerator_clock_level);

    // Evaluate intermediate edges now. A coincident edge shares the core evaluation below.
    if (accelerator_clock_phase != 0) {
      step();
    }
  }
#endif // CONFIG_HAS_ACCELERATOR_CLOCK
  set_clock(core_clock_level);
#ifdef CONFIG_HAS_SOC_ASYNC_CLOCK
  if (soc_clock_toggled) {
    set_soc_async_clock(soc_clock_level);
  }
#endif // CONFIG_HAS_SOC_ASYNC_CLOCK
  step();
  return uart_posedge;
}

void VerilatorSim::single_cycle(const std::function<void()> &memory_tick, const std::function<bool()> &should_dump,
                                const std::function<bool()> &should_dump_full) {
  const bool uart_posedge_hi = half_cycle(1);
  if (should_dump())
    waveform_tick();
  memory_tick();
  if (uart_posedge_hi)
    step_uart();
  const bool uart_posedge_lo = half_cycle(0);
  if (should_dump_full())
    waveform_tick();
  if (uart_posedge_lo)
    step_uart();
}

void VerilatorSim::reset_cycle(bool dump) {
  set_reset(1);
  half_cycle(1);
  if (dump)
    waveform_tick();
  half_cycle(0);
  if (dump)
    waveform_tick();
  set_reset(0);
}

#ifdef CONFIG_HAS_SOC_ASYNC_CLOCK
size_t VerilatorSim::min_reset_cycles() const {
  // Hold reset for at least 4 full SoC clock cycles (8 * soc_clock_div half-cycles)
  // so synchronous-reset and multi-stage ResetGen chains in socAsyncClock flush cleanly.
  return static_cast<size_t>(soc_clock_div) * 4;
}
#endif // CONFIG_HAS_SOC_ASYNC_CLOCK

#if defined(CONFIG_HAS_ACCELERATOR_CLOCK) || defined(CONFIG_HAS_SOC_ASYNC_CLOCK)
void VerilatorSim::save_extra_state(const std::function<void(void *, size_t)> &write) {
#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
  write(&accelerator_clock_phase, sizeof(accelerator_clock_phase));
  write(&accelerator_clock_level, sizeof(accelerator_clock_level));
#endif // CONFIG_HAS_ACCELERATOR_CLOCK
#ifdef CONFIG_HAS_SOC_ASYNC_CLOCK
  write(&soc_clock_div, sizeof(soc_clock_div));
  write(&soc_clock_phase, sizeof(soc_clock_phase));
  write(&soc_clock_level, sizeof(soc_clock_level));
#endif // CONFIG_HAS_SOC_ASYNC_CLOCK
}

void VerilatorSim::load_extra_state(const std::function<void(void *, size_t)> &read) {
#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
  read(&accelerator_clock_phase, sizeof(accelerator_clock_phase));
  unsigned saved_accelerator_clock_level = 0;
  read(&saved_accelerator_clock_level, sizeof(saved_accelerator_clock_level));
  accelerator_clock_level = get_accelerator_clock();
  if (accelerator_clock_phase >= accelerator_clock_half_period ||
      saved_accelerator_clock_level != accelerator_clock_level) {
    printf("Invalid accelerator clock snapshot: phase=%" PRIu64 " level=%u, DUT level=%u, half-period=%" PRIu32 "\n",
           accelerator_clock_phase, saved_accelerator_clock_level, accelerator_clock_level,
           accelerator_clock_half_period);
    assert(0);
  }
#endif // CONFIG_HAS_ACCELERATOR_CLOCK
#ifdef CONFIG_HAS_SOC_ASYNC_CLOCK
  uint32_t saved_soc_clock_div = 0;
  read(&saved_soc_clock_div, sizeof(saved_soc_clock_div));
  read(&soc_clock_phase, sizeof(soc_clock_phase));
  unsigned saved_soc_clock_level = 0;
  read(&saved_soc_clock_level, sizeof(saved_soc_clock_level));
  soc_clock_level = get_soc_async_clock();
  if (saved_soc_clock_div != soc_clock_div || soc_clock_phase >= soc_clock_div ||
      saved_soc_clock_level != soc_clock_level) {
    printf("Invalid SoC async clock snapshot: saved_div=%" PRIu32 " div=%" PRIu32 " phase=%" PRIu64
           " level=%u, DUT level=%u\n",
           saved_soc_clock_div, soc_clock_div, soc_clock_phase, saved_soc_clock_level, soc_clock_level);
    assert(0);
  }
#endif // CONFIG_HAS_SOC_ASYNC_CLOCK
}
#endif // CONFIG_HAS_ACCELERATOR_CLOCK || CONFIG_HAS_SOC_ASYNC_CLOCK

void VerilatorSim::atClone() {
#ifdef VERILATOR_VERSION_INTEGER // >= v4.220
#if VERILATOR_VERSION_INTEGER >= 5016000
  // This will cause 288 bytes leaked for each one fork call.
  // However, one million snapshots cause only 288MB leaks, which is still acceptable.
  // See verilator/test_regress/t/t_wrapper_clone.cpp:48 to avoid leaks.
  dut->atClone();
#else
#error Please use Verilator v5.016 or newer versions.
#endif                 // check VERILATOR_VERSION_INTEGER values
#elif EMU_THREAD > 1   // VERILATOR_VERSION_INTEGER not defined
#ifdef VERILATOR_4_210 // v4.210 <= version < 4.220
  dut->vlSymsp->__Vm_threadPoolp = new VlThreadPool(dut_ptr->contextp(), EMU_THREAD - 1, 0);
#else                  // older than v4.210
  dut->__Vm_threadPoolp = new VlThreadPool(dut_ptr->contextp(), EMU_THREAD - 1, 0);
#endif
#endif
}

#if VM_TRACE == 1
void VerilatorSim::waveform_init(uint64_t cycles) {
  waveform = new EmuWaveform(trace_bind, cycles);
}

void VerilatorSim::waveform_init(uint64_t cycles, const char *filename) {
  waveform = new EmuWaveform(trace_bind, cycles, filename);
}

#endif // VM_TRACE == 1

void VerilatorSim::waveform_tick() {
#if VM_TRACE == 1
  waveform->tick();
#else
  report_waveform_error();
#endif // VM_TRACE == 1
}

#ifdef VM_SAVABLE
void VerilatorSim::snapshot_init() {
  snapshot_slot = new VerilatedSaveMem[2];
}

void VerilatorSim::snapshot_save(int index) {
  if (snapshot_slot) {
    if (index >= 0) {
      snapshot_slot[index].save();
    } else if (index == -1) {
      Info("Saving snapshots to file system. Please wait.\n");
      snapshot_slot[0].save();
      snapshot_slot[1].save();
      Info("Please remove unused snapshots manually\n");
    }
  }
}

std::function<void(void *, size_t)> VerilatorSim::snapshot_take() {
  static int last_slot = 0;
  VerilatedSaveMem &stream = snapshot_slot[last_slot];
  last_slot = !last_slot;

  stream.init(create_noop_filename(".snapshot"));
  stream << *dut;
  stream.flush();

  return [&stream](void *datap, size_t size) { stream.unbuf_write(datap, size); };
}

std::function<void(void *, size_t)> VerilatorSim::snapshot_load(const char *filename) {
  auto stream = std::make_shared<VerilatedRestoreMem>();
  stream->open(filename);
  *stream >> *dut;

  return [stream](void *datap, size_t size) { stream->read((uint8_t *)datap, size); };
}
#endif // VM_SAVABLE
