/***************************************************************************************
* Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of Sciences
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

#ifndef __SIMULATOR_GRHSIM_H
#define __SIMULATOR_GRHSIM_H

#include "grhsim_model_select.hpp"
#include <array>
#include <type_traits>

namespace grhsim_detail {

template <typename Model>
concept CycleModel = requires(Model &model) { model.step(); };

template <typename T>
struct always_false : std::false_type {};

template <typename T>
inline uint64_t port_read(const T &value) {
  using RawT = std::remove_cv_t<std::remove_reference_t<T>>;
  if constexpr (std::is_same_v<RawT, bool>) {
    return value ? 1 : 0;
  } else if constexpr (std::is_integral_v<RawT>) {
    return static_cast<uint64_t>(value);
  } else {
    static_assert(always_false<RawT>::value, "unsupported grhsim port type");
  }
}

template <typename T, size_t N>
inline uint64_t port_read(const std::array<T, N> &value) {
  constexpr size_t kElemBits = sizeof(T) * 8;
  constexpr size_t kMaxElems = (64 + kElemBits - 1) / kElemBits;
  const size_t limit = N < kMaxElems ? N : kMaxElems;
  uint64_t out = 0;
  for (size_t i = 0; i < limit; ++i) {
    out |= static_cast<uint64_t>(value[i]) << (i * kElemBits);
  }
  return out;
}

template <typename T>
inline void port_write(T &dest, uint64_t value) {
  using RawT = std::remove_cv_t<std::remove_reference_t<T>>;
  if constexpr (std::is_same_v<RawT, bool>) {
    dest = (value & 1) != 0;
  } else if constexpr (std::is_integral_v<RawT>) {
    dest = static_cast<RawT>(value);
  } else {
    static_assert(always_false<RawT>::value, "unsupported grhsim port type");
  }
}

template <typename T, size_t N>
inline void port_write(std::array<T, N> &dest, uint64_t value) {
  constexpr size_t kElemBits = sizeof(T) * 8;
  constexpr uint64_t kMask = kElemBits >= 64 ? ~uint64_t(0) : ((uint64_t(1) << kElemBits) - 1);
  for (size_t i = 0; i < N; ++i) {
    const size_t shift = i * kElemBits;
    dest[i] = shift >= 64 ? T(0) : static_cast<T>((value >> shift) & kMask);
  }
}

template <typename Model>
inline void set_clock(Model &model, unsigned clock) {
  if constexpr (!CycleModel<Model>) {
    port_write(model.clock, clock);
  }
}

template <typename Model>
inline void step(Model &model) {
  if constexpr (CycleModel<Model>) {
    model.step();
  } else {
    model.eval();
  }
}

// FIRRTL keeps escaped field separators; older SV models use flat names.
// Prefer the escaped member when a model exposes both spellings.
#define GRHSIM_DIFFTEST_PORT(name, escaped, flat)                       \
  template <typename Model>                                         \
  inline auto name(Model &model, int) -> decltype((model.escaped)) {   \
    return model.escaped;                                           \
  }                                                                 \
  template <typename Model>                                         \
  inline auto name(Model &model, long) -> decltype((model.flat)) {     \
    return model.flat;                                              \
  }                                                                 \
  template <typename Model>                                         \
  inline decltype(auto) name(Model &model) {                          \
    return name(model, 0);                                          \
  }

GRHSIM_DIFFTEST_PORT(uart_out_valid, difftest__DOT__uart__DOT__out__DOT__valid, difftest_uart_out_valid)
GRHSIM_DIFFTEST_PORT(uart_out_ch, difftest__DOT__uart__DOT__out__DOT__ch, difftest_uart_out_ch)
GRHSIM_DIFFTEST_PORT(uart_in_valid, difftest__DOT__uart__DOT__in__DOT__valid, difftest_uart_in_valid)
GRHSIM_DIFFTEST_PORT(uart_in_ch, difftest__DOT__uart__DOT__in__DOT__ch, difftest_uart_in_ch)
GRHSIM_DIFFTEST_PORT(difftest_exit, difftest__DOT__exit, difftest_exit)
GRHSIM_DIFFTEST_PORT(difftest_step, difftest__DOT__step, difftest_step)
GRHSIM_DIFFTEST_PORT(perf_clean, difftest__DOT__perfCtrl__DOT__clean, difftest_perfCtrl_clean)
GRHSIM_DIFFTEST_PORT(perf_dump, difftest__DOT__perfCtrl__DOT__dump, difftest_perfCtrl_dump)
GRHSIM_DIFFTEST_PORT(log_begin, difftest__DOT__logCtrl__DOT__begin, difftest_logCtrl_begin)
GRHSIM_DIFFTEST_PORT(log_end, difftest__DOT__logCtrl__DOT__end, difftest_logCtrl_end)

#undef GRHSIM_DIFFTEST_PORT

} // namespace grhsim_detail

class GrhSIMDiffTestSim final : public Simulator {
private:
  GrhSIMModel *dut;
  bool phase_timing_enabled_ = false;
  uint64_t model_step_count_ = 0;
  uint64_t model_step_time_us_ = 0;

protected:
  inline unsigned get_uart_out_valid() override {
    return static_cast<unsigned>(grhsim_detail::port_read(grhsim_detail::uart_out_valid(*dut)));
  }
  inline uint8_t get_uart_out_ch() override {
    return static_cast<uint8_t>(grhsim_detail::port_read(grhsim_detail::uart_out_ch(*dut)));
  }
  inline unsigned get_uart_in_valid() override {
    return static_cast<unsigned>(grhsim_detail::port_read(grhsim_detail::uart_in_valid(*dut)));
  }
  inline void set_uart_in_ch(uint8_t ch) override {
    grhsim_detail::port_write(grhsim_detail::uart_in_ch(*dut), ch);
  }

public:
  static constexpr bool cycle_model = grhsim_detail::CycleModel<GrhSIMModel>;

  GrhSIMDiffTestSim();
  ~GrhSIMDiffTestSim();

  void waveform_init(uint64_t cycles) override;
  void waveform_init(uint64_t cycles, const char *filename) override;
  void waveform_tick() override;
  void step() override;
  SimulatorRuntimeStats runtime_stats() const override;
  void set_runtime_profile_enabled(bool enabled) override;
  void dump_runtime_profile() const override;

  inline void set_clock(unsigned clock) override {
    grhsim_detail::set_clock(*dut, clock);
  }
  inline void set_reset(unsigned reset) override {
    grhsim_detail::port_write(dut->reset, reset);
  }

  inline uint64_t get_difftest_exit() override {
    return grhsim_detail::port_read(grhsim_detail::difftest_exit(*dut));
  }
  inline uint64_t get_difftest_step() override {
    return grhsim_detail::port_read(grhsim_detail::difftest_step(*dut));
  }

  inline void set_perf_clean(unsigned clean) override {
    grhsim_detail::port_write(grhsim_detail::perf_clean(*dut), clean);
  }
  inline void set_perf_dump(unsigned dump) override {
    grhsim_detail::port_write(grhsim_detail::perf_dump(*dut), dump);
  }

  inline void set_log_begin(uint64_t begin) override {
    grhsim_detail::port_write(grhsim_detail::log_begin(*dut), begin);
  }
  inline void set_log_end(uint64_t end) override {
    grhsim_detail::port_write(grhsim_detail::log_end(*dut), end);
  }
};

#endif // __SIMULATOR_GRHSIM_H
