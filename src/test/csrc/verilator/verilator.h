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

#ifndef __SIMULATOR_VERILATOR_H
#define __SIMULATOR_VERILATOR_H

#include "VSimTop.h"
#include "VSimTop__Syms.h"
#include "waveform.h"
#ifdef VM_SAVABLE
#include "snapshot.h"
#endif // VM_SAVABLE

class VerilatorSim final : public Simulator {
private:
  VSimTop *dut;

  inline void set_clock(unsigned clock) {
    dut->clock = clock;
  }
#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
  inline void set_accelerator_clock(unsigned clock) {
    dut->acceleratorClock = clock;
  }
  inline unsigned get_accelerator_clock() const {
    return dut->acceleratorClock;
  }
#endif // CONFIG_HAS_ACCELERATOR_CLOCK
#ifdef CONFIG_HAS_SOC_ASYNC_CLOCK
  inline void set_soc_async_clock(unsigned clock) {
    dut->socAsyncClock = clock;
  }
  inline unsigned get_soc_async_clock() const {
    return dut->socAsyncClock;
  }
#endif // CONFIG_HAS_SOC_ASYNC_CLOCK
  inline void set_reset(unsigned reset) {
    dut->reset = reset;
  }
  inline void step() {
    dut->eval();
  }

  void waveform_tick();

  bool half_cycle(unsigned core_clock_level); // Returns true on a rising edge of the UART clock.
#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
  uint32_t core_clock_half_period = 1;
  uint32_t accelerator_clock_half_period = 1;
  uint64_t accelerator_clock_phase = 0;
  unsigned accelerator_clock_level = 0;
#endif // CONFIG_HAS_ACCELERATOR_CLOCK
#ifdef CONFIG_HAS_SOC_ASYNC_CLOCK
  uint32_t soc_clock_div = 5;
  uint64_t soc_clock_phase = 0;
  unsigned soc_clock_level = 0;
#endif // CONFIG_HAS_SOC_ASYNC_CLOCK

#if VM_TRACE == 1
  TraceBindFunc trace_bind = [this](VerilatedTraceBaseC *tfp, int levels) { this->dut->trace(tfp, levels); };
  EmuWaveform *waveform = nullptr;
#endif // VM_TRACE == 1

#ifdef VM_SAVABLE
  VerilatedSaveMem *snapshot_slot = nullptr;
#endif // VM_SAVABLE

protected:
  inline unsigned get_uart_out_valid() override {
    return dut->difftest_uart_out_valid;
  }
  inline uint8_t get_uart_out_ch() override {
    return dut->difftest_uart_out_ch;
  }
  inline unsigned get_uart_in_valid() override {
    return dut->difftest_uart_in_valid;
  }
  inline void set_uart_in_ch(uint8_t ch) override {
    dut->difftest_uart_in_ch = ch;
  }

public:
#if VM_COVERAGE == 1
  void save_coverage() const override;
#endif
  VerilatorSim();
  ~VerilatorSim();

  inline uint64_t get_difftest_exit() override {
    return dut->difftest_exit;
  }
  inline uint64_t get_difftest_step() override {
    return dut->difftest_step;
  }

  inline void set_perf_clean(unsigned clean) override {
    dut->difftest_perfCtrl_clean = clean;
  }
  inline void set_perf_dump(unsigned dump) override {
    dut->difftest_perfCtrl_dump = dump;
  }

  inline void set_log_begin(uint64_t begin) override {
    dut->difftest_logCtrl_begin = begin;
  }
  inline void set_log_end(uint64_t end) override {
    dut->difftest_logCtrl_end = end;
  }

  void atClone() override;

  void single_cycle(const std::function<void()> &memory_tick, const std::function<bool()> &should_dump,
                    const std::function<bool()> &should_dump_full) override;
  void reset_cycle(bool dump) override;
#ifdef CONFIG_HAS_SOC_ASYNC_CLOCK
  size_t min_reset_cycles() const override;
#endif // CONFIG_HAS_SOC_ASYNC_CLOCK
  void configure_clocks(uint32_t core_half_period, uint32_t accelerator_half_period) override;
#if defined(CONFIG_HAS_ACCELERATOR_CLOCK) || defined(CONFIG_HAS_SOC_ASYNC_CLOCK)
  void save_extra_state(const std::function<void(void *, size_t)> &write) override;
  void load_extra_state(const std::function<void(void *, size_t)> &read) override;
#endif // CONFIG_HAS_ACCELERATOR_CLOCK || CONFIG_HAS_SOC_ASYNC_CLOCK

#if VM_TRACE == 1
  void waveform_init(uint64_t cycles) override;
  void waveform_init(uint64_t cycles, const char *filename) override;
#endif // VM_TRACE == 1

#ifdef VM_SAVABLE
  void snapshot_init() override;
  void snapshot_save(int index) override;
  std::function<void(void *, size_t)> snapshot_take() override;
  std::function<void(void *, size_t)> snapshot_load(const char *filename) override;
#endif // VM_SAVABLE
};

#endif // __SIMULATOR_VERILATOR_H
