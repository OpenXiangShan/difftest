// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include GRHSIM_HEADER
#include "args.h"
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <unistd.h>

#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
#error "GRHSIM currently supports a single SimTop clock"
#endif

class GrhsimSim final : public Simulator {
private:
  GRHSIM_MODEL dut;
#if WOLVRIX_GRHSIM_DEEP_TRACE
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
    for (const char *input: {args.image, args.flash_bin, args.gcpt_restore, "/proc/self/exe"})
      protect(input);
#ifdef WITH_DRAMSIM3
    protect(args.dramsim3_ini ? args.dramsim3_ini : DRAMSIM3_CONFIG);
#endif
#ifdef SDCARD_IMAGE
    protect(SDCARD_IMAGE);
#endif
#ifndef CONFIG_NO_DIFFTEST
    extern const char *difftest_ref_so;
    protect(difftest_ref_so);
    if (!difftest_ref_so && args.enable_diff) {
      const char *home = std::getenv("NEMU_HOME");
#ifdef REF_HOME
      if (!home)
        home = REF_HOME;
#endif
      if (home)
        protect((std::filesystem::path(home) / "build/riscv64-nemu-interpreter-so").c_str());
    }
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
#if WOLVRIX_GRHSIM_DEBUG_HISTORY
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
  void configure_debug(const CommonArgs &args) try {
    if (args.enable_waveform && !WOLVRIX_GRHSIM_WAVEFORM)
      throw std::runtime_error("Waveform not supported. Build GRHSIM with EMU_TRACE=fst");
#if WOLVRIX_GRHSIM_DEBUG_HISTORY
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
    waveform_time = cycles;
    tracing = true;
  } catch (const std::exception &error) {
    debug_error(error);
  }
#endif

  void single_cycle(const std::function<void()> &memory_tick, const std::function<bool()> &should_dump,
                    const std::function<bool()> &should_dump_full) override {
#if WOLVRIX_GRHSIM_WAVEFORM
    // Decide both edges before DPI can advance cycleCnt. Each predicate may
    // maintain its own cycle counter when DiffTest is compiled out.
    const bool dump = tracing && should_dump();
    const bool full = tracing && should_dump_full();
#endif
    half_cycle(true);
#if WOLVRIX_GRHSIM_WAVEFORM
    if (dump && full)
      dump_waveform();
#endif
    memory_tick();
    step_uart();
    half_cycle(false);
#if WOLVRIX_GRHSIM_WAVEFORM
    if (dump)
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
