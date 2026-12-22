/***************************************************************************************
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
* Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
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

#ifndef __GRHSIM_H
#define __GRHSIM_H

#include GRHSIM_HEADER
#include "args.h"
#ifndef CONFIG_NO_DIFFTEST
#include "refproxy.h"
#endif
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>

#if defined(CONFIG_HAS_ACCELERATOR_CLOCK) || defined(CONFIG_DIFFTEST_BATCH) || defined(CONFIG_DIFFTEST_DELTA) || \
    defined(CONFIG_DIFFTEST_FPGA)
#error "GRHSIM currently supports a single SimTop clock"
#endif

// Validate generated APIs, including external models without an emitted Makefile.
template <class Model> constexpr bool has_waveform = requires { &Model::dump_waveform; };
template <class Model> constexpr bool has_deep_trace = requires { &Model::Debug::dump_waveform; };
static_assert(has_waveform<GRHSIM_MODEL> == WOLVRIX_GRHSIM_WAVEFORM, "Match EMU_TRACE to the GRHSIM model");
static_assert(has_deep_trace<GRHSIM_MODEL> == WOLVRIX_GRHSIM_DEEP_TRACE,
              "Match GRHSIM_TRACE_LEVEL to the GRHSIM model");

class GrhsimSim final : public Simulator {
private:
  GRHSIM_MODEL dut;
#if WOLVRIX_GRHSIM_DEEP_TRACE || (defined(WOLVRIX_GRHSIM_DEBUG_HISTORY) && WOLVRIX_GRHSIM_DEBUG_HISTORY)
  std::unique_ptr<GRHSIM_MODEL::Debug> debug;
  GRHSIM_MODEL::Debug &observer() {
    if (!debug) {
      debug = std::make_unique<GRHSIM_MODEL::Debug>(dut);
    }
    return *debug;
  }
#endif

  [[noreturn]] static void debug_error(const std::exception &error) {
    fprintf(stderr, "GRHSIM Difftest: %s\n", error.what());
    std::exit(EXIT_FAILURE);
  }

  // FST truncates the file before the emulator opens the guest image.
  static void check_debug_paths(const CommonArgs &args) {
    const char *wave = args.enable_waveform ? args.wave_path : nullptr;
    auto same_file = [](const char *a, const char *b) {
      if (!a || !*a || !b || !*b)
        return false;
      std::error_code ec;
      return std::filesystem::equivalent(a, b, ec) ||
             std::filesystem::weakly_canonical(std::filesystem::absolute(a)) ==
                 std::filesystem::weakly_canonical(std::filesystem::absolute(b));
    };
    auto protect = [&](const char *input) {
      if (same_file(wave, input))
        throw std::runtime_error("GRHSIM debug output would overwrite an input");
    };
    for (const char *input: {args.image, args.flash_bin, args.gcpt_restore, args.instr_trace, args.cst_file,
                             args.snapshot_path, args.trace_name, args.refdrive_trace_name, "/proc/self/exe"})
      protect(input);
#ifdef WITH_DRAMSIM3
    protect(args.dramsim3_ini ? args.dramsim3_ini : DRAMSIM3_CONFIG);
#endif
#ifdef SDCARD_IMAGE
    protect(SDCARD_IMAGE);
#endif
#ifndef CONFIG_NO_DIFFTEST
    protect(difftest_ref_so);
#ifdef LINKED_REFPROXY_LIB
    protect(LINKED_REFPROXY_LIB);
#else
    if (!difftest_ref_so && args.enable_diff) {
      const char *home = std::getenv(REF_PROXY::home_env);
#ifdef REF_HOME
      if (!home)
        home = REF_HOME;
#endif
      if (home)
        protect((std::filesystem::path(home) / REF_PROXY::library).c_str());
    }
#endif
#endif
  }

#if WOLVRIX_GRHSIM_WAVEFORM
  static std::string debug_path(const char *extension) {
    // The standard filename only has second resolution. Concurrent runs may
    // share NOOP_HOME and start within the same second.
    std::string path = create_noop_filename(nullptr);
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    return path + "-" + std::to_string(getpid()) + extension;
  }
#endif
#if WOLVRIX_GRHSIM_WAVEFORM
  // waveform_init creates the observer before enabling tracing.
  void dump_waveform() {
#if WOLVRIX_GRHSIM_DEEP_TRACE
    debug->dump_waveform(waveform_time++);
#else
    dut.dump_waveform(waveform_time++);
#endif
  }
  uint64_t waveform_time = 0;
  bool tracing = false;
#endif

  void half_cycle(bool level) {
    dut.clock = level;
#if defined(WOLVRIX_GRHSIM_DEBUG_HISTORY) && WOLVRIX_GRHSIM_DEBUG_HISTORY
    if (debug)
      debug->eval();
    else
      dut.eval();
#else
    dut.eval();
#endif
  }

  // firtool flattens the same ports that FIRRTL exposes as bundle fields.
  // Select by model type so GRHSIM_MODEL_DIR also works without generation flags.
#define GRHSIM_PORT(flat, field)                       \
  []<class Model>(Model &model) -> auto & {            \
    if constexpr (requires { model.difftest_##flat; }) \
      return model.difftest_##flat;                    \
    else                                               \
      return model.difftest__DOT__##field;             \
  }(dut)

protected:
  unsigned get_uart_out_valid() override {
    return GRHSIM_PORT(uart_out_valid, uart__DOT__out__DOT__valid);
  }
  uint8_t get_uart_out_ch() override {
    return GRHSIM_PORT(uart_out_ch, uart__DOT__out__DOT__ch);
  }
  unsigned get_uart_in_valid() override {
    return GRHSIM_PORT(uart_in_valid, uart__DOT__in__DOT__valid);
  }
  void set_uart_in_ch(uint8_t ch) override {
    GRHSIM_PORT(uart_in_ch, uart__DOT__in__DOT__ch) = ch;
  }

public:
  void configure_debug(const CommonArgs &args) override try {
    if (args.enable_fork)
      throw std::runtime_error("GRHSIM does not support LightSSS (--enable-fork)");
    if (args.enable_waveform && args.wave_path && !*args.wave_path)
      throw std::runtime_error("Empty GRHSIM waveform path");
    if (args.enable_waveform && !WOLVRIX_GRHSIM_WAVEFORM)
      throw std::runtime_error("Waveform not supported. Build GRHSIM with EMU_TRACE=fst");
#if defined(WOLVRIX_GRHSIM_DEBUG_HISTORY) && WOLVRIX_GRHSIM_DEBUG_HISTORY
    if (args.enable_waveform)
      observer();
#endif
    if (args.enable_waveform)
      check_debug_paths(args);
  } catch (const std::exception &error) {
    debug_error(error);
  }

  GrhsimSim() {
    // init() clears all ports, including reset and the log controls.
    dut.init();
  }

#if WOLVRIX_GRHSIM_WAVEFORM
  void waveform_init(uint64_t cycles) override {
    waveform_init(cycles, nullptr);
  }

  void waveform_init(uint64_t cycles, const char *filename) override try {
    const std::string path = filename ? filename : debug_path(".fst");
#if WOLVRIX_GRHSIM_DEEP_TRACE
    observer().configure_waveform(true, path.c_str());
#else
    dut.configure_waveform(true, path.c_str());
#endif
    if (!dut.waveform_enabled())
      throw std::runtime_error("Cannot open GRHSIM FST waveform " + path);
    Info("dump wave to %s...\n", path.c_str());
    waveform_time = cycles;
    tracing = true;
  } catch (const std::exception &error) {
    debug_error(error);
  }
#endif

  void single_cycle(const std::function<void()> &memory_tick, const std::function<bool()> &should_dump,
                    const std::function<bool()> &should_dump_full) override {
    half_cycle(true);
#if WOLVRIX_GRHSIM_WAVEFORM
    // The rising edge updates the DPI cycle counter.
    if (tracing && should_dump())
      dump_waveform();
#endif
    memory_tick();
    step_uart();
    half_cycle(false);
#if WOLVRIX_GRHSIM_WAVEFORM
    if (tracing && should_dump_full())
      dump_waveform();
#endif
  }

  void reset_cycle(bool dump) override {
    dut.reset = true;
    half_cycle(true);
#if WOLVRIX_GRHSIM_WAVEFORM
    if (tracing && dump)
      dump_waveform();
#endif
    half_cycle(false);
#if WOLVRIX_GRHSIM_WAVEFORM
    if (tracing && dump)
      dump_waveform();
#endif
    dut.reset = false;
  }

  uint64_t get_difftest_exit() override {
    return GRHSIM_PORT(exit, exit);
  }
  uint64_t get_difftest_step() override {
    return GRHSIM_PORT(step, step);
  }
  void set_perf_clean(unsigned clean) override {
    GRHSIM_PORT(perfCtrl_clean, perfCtrl__DOT__clean) = clean;
  }
  void set_perf_dump(unsigned dump) override {
    GRHSIM_PORT(perfCtrl_dump, perfCtrl__DOT__dump) = dump;
  }
  void set_log_begin(uint64_t begin) override {
    GRHSIM_PORT(logCtrl_begin, logCtrl__DOT__begin) = begin;
  }
  void set_log_end(uint64_t end) override {
    GRHSIM_PORT(logCtrl_end, logCtrl__DOT__end) = end;
  }
#undef GRHSIM_PORT
};

#endif
