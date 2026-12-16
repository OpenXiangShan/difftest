// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include GRHSIM_HEADER

#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
#error "GRHSIM currently supports a single SimTop clock"
#endif

class GrhsimSim final : public Simulator {
private:
  GRHSIM_MODEL dut;
  bool settled = false;

  void half_cycle(bool level) {
    if (!settled) {
      // Settle the initial inputs before the first rising edge.
      dut.clock = false;
      dut.eval();
      settled = true;
    }
    dut.clock = level;
    dut.eval();
  }

protected:
  unsigned get_uart_out_valid() override {
    return dut.difftest__DOT__uart__DOT__out__DOT__valid;
  }
  uint8_t get_uart_out_ch() override {
    return dut.difftest__DOT__uart__DOT__out__DOT__ch;
  }
  unsigned get_uart_in_valid() override {
    return dut.difftest__DOT__uart__DOT__in__DOT__valid;
  }
  void set_uart_in_ch(uint8_t ch) override {
    dut.difftest__DOT__uart__DOT__in__DOT__ch = ch;
  }

public:
  GrhsimSim() {
    // init() clears all ports, including reset and the log controls.
    dut.init();
  }

  void single_cycle(const std::function<void()> &memory_tick, const std::function<bool()> &,
                    const std::function<bool()> &) override {
    half_cycle(true);
    memory_tick();
    step_uart();
    half_cycle(false);
  }

  void reset_cycle(bool) override {
    dut.reset = true;
    half_cycle(true);
    half_cycle(false);
    dut.reset = false;
  }

  uint64_t get_difftest_exit() override {
    return dut.difftest__DOT__exit;
  }
  uint64_t get_difftest_step() override {
    return dut.difftest__DOT__step;
  }
  void set_perf_clean(unsigned clean) override {
    dut.difftest__DOT__perfCtrl__DOT__clean = clean;
  }
  void set_perf_dump(unsigned dump) override {
    dut.difftest__DOT__perfCtrl__DOT__dump = dump;
  }
  void set_log_begin(uint64_t begin) override {
    dut.difftest__DOT__logCtrl__DOT__begin = begin;
  }
  void set_log_end(uint64_t end) override {
    dut.difftest__DOT__logCtrl__DOT__end = end;
  }
};
