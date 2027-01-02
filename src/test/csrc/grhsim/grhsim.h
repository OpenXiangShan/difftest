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
#if GRHSIM_SNAPSHOT
#include "compress.h"
#include "ram.h"
#include <sys/mman.h>
#include <zlib.h>
#endif
#ifndef CONFIG_NO_DIFFTEST
#include "refproxy.h"
#endif
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <unistd.h>

#if defined(CONFIG_HAS_ACCELERATOR_CLOCK) || defined(CONFIG_HAS_SOC_ASYNC_CLOCK) || defined(CONFIG_DIFFTEST_BATCH) || \
    defined(CONFIG_DIFFTEST_DELTA) || defined(CONFIG_DIFFTEST_FPGA)
#error "GRHSIM currently supports a single SimTop clock"
#endif

// Validate generated APIs, including external models without an emitted Makefile.
template <class Model> constexpr bool has_waveform = requires { &Model::dump_waveform; };
template <class Model> constexpr bool has_deep_trace = requires { &Model::Debug::dump_waveform; };
template <class Model> constexpr bool has_debug_history = requires { &Model::Debug::transfer_history; };
template <class Model>
constexpr bool has_fork_hooks = requires(Model &model) {
  model.prepare_fork();
  model.resume_after_fork();
};
template <class Model>
constexpr bool has_snapshot = requires {
  &Model::save_snapshot;
  &Model::load_snapshot;
};
static_assert(has_waveform<GRHSIM_MODEL> == GRHSIM_WAVEFORM, "Match EMU_TRACE to the GRHSIM model");
static_assert(has_deep_trace<GRHSIM_MODEL> == GRHSIM_DEEP_TRACE, "Match GRHSIM_TRACE_LEVEL to the GRHSIM model");
static_assert(has_snapshot<GRHSIM_MODEL> == GRHSIM_SNAPSHOT, "Match EMU_SNAPSHOT to the GRHSIM model");

template <class Model> constexpr bool has_coverage = requires { &Model::Debug::write_coverage; };
static_assert(has_coverage<GRHSIM_MODEL> == GRHSIM_COVERAGE, "Match EMU_COVERAGE to the GRHSIM model");

class GrhsimSim final : public Simulator {
private:
  GRHSIM_MODEL dut;
  inline static thread_local GRHSIM_MODEL *fork_model = nullptr;

  template <class Model> static void enable_fork(Model &model) {
    if constexpr (has_fork_hooks<Model>) {
      static const int status = pthread_atfork(
          [] {
            if (Model *active = fork_model)
              active->prepare_fork();
          },
          [] {
            if (Model *active = fork_model)
              active->resume_after_fork();
          },
          [] { fork_model = nullptr; });
      if (status || fork_model)
        throw std::runtime_error("Cannot register GRHSIM fork handlers");
      fork_model = &model;
    } else {
      throw std::runtime_error("Regenerate the GRHSIM model with LightSSS fork hooks");
    }
  }
#if GRHSIM_SNAPSHOT
  // Match Verilator's two rolling slots. Only nonzero words need backing pages.
  struct Slot {
    std::string path;
    std::shared_ptr<uint8_t> data;
    size_t used = 0;
  } slots[2];
  int next_slot = 0;
#endif
#if GRHSIM_COVERAGE || GRHSIM_DEEP_TRACE
  std::unique_ptr<GRHSIM_MODEL::Debug> debug;
  GRHSIM_MODEL::Debug &observer() {
    if (!debug) {
      debug = std::make_unique<GRHSIM_MODEL::Debug>(dut);
#if GRHSIM_COVERAGE
      debug->configure_coverage(!coverage_path.empty());
#endif
    }
    return *debug;
  }
#if GRHSIM_SNAPSHOT
  static void transfer_history(auto &debug, auto &transfer, bool loading) {
    if constexpr (requires { debug->transfer_history(transfer, loading); })
      debug->transfer_history(transfer, loading);
#if GRHSIM_COVERAGE
    else if (loading && debug)
      debug->resync();
#endif
  }
#endif
#endif

  [[noreturn]] static void debug_error(const std::exception &error) {
    fprintf(stderr, "GRHSIM Difftest: %s\n", error.what());
    std::exit(EXIT_FAILURE);
  }

  // FST truncates the file before the emulator opens the guest image.
  static void check_debug_paths(const CommonArgs &args, const char *coverage = nullptr) {
    const char *wave = args.enable_waveform || args.enable_fork ? args.wave_path : nullptr;
    auto same_file = [](const char *a, const char *b) {
      if (!a || !*a || !b || !*b)
        return false;
      std::error_code ec;
      return std::filesystem::equivalent(a, b, ec) ||
             std::filesystem::weakly_canonical(std::filesystem::absolute(a)) ==
                 std::filesystem::weakly_canonical(std::filesystem::absolute(b));
    };
    if (same_file(coverage, wave))
      throw std::runtime_error("GRHSIM coverage path conflicts with the waveform");
    auto protect = [&](const char *input) {
      if (same_file(wave, input) || same_file(coverage, input))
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

#if GRHSIM_COVERAGE
  std::string coverage_path;
#endif
#if GRHSIM_WAVEFORM || GRHSIM_SNAPSHOT || GRHSIM_COVERAGE
  static std::string debug_path(const char *extension) {
    // The standard filename only has second resolution. Concurrent runs may
    // share NOOP_HOME and start within the same second.
    std::string path = create_noop_filename(nullptr);
    std::filesystem::create_directories(std::filesystem::path(path).parent_path());
    return path + "-" + std::to_string(getpid()) + extension;
  }
#endif
#if GRHSIM_WAVEFORM
  const char *fork_wave_path = nullptr;
  // waveform_init creates the observer before enabling tracing.
  void dump_waveform() {
#if GRHSIM_DEEP_TRACE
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
#if GRHSIM_COVERAGE || GRHSIM_DEEP_TRACE
    if (debug) {
      debug->eval();
      return;
    }
#endif
    dut.eval();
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
#if GRHSIM_SNAPSHOT
  void snapshot_init() override {
#if GRHSIM_COVERAGE || GRHSIM_DEEP_TRACE
    if constexpr (has_debug_history<GRHSIM_MODEL>)
      observer();
#endif
  }

  std::function<void(void *, size_t)> snapshot_take() override {
    auto &slot = slots[next_slot];
    next_slot ^= 1;
    slot = {};
    slot.path = debug_path(".snapshot.gz");
    const size_t capacity = 3 * simMemory->get_size();
    void *buffer = mmap(nullptr, capacity, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | MAP_NORESERVE, -1, 0);
    if (buffer == MAP_FAILED)
      throw std::runtime_error("Cannot allocate GRHSIM snapshot");
    slot.data.reset(static_cast<uint8_t *>(buffer), [capacity](uint8_t *p) { munmap(p, capacity); });
    auto write = [&slot, capacity](void *data, size_t size) {
      if (size > capacity - slot.used)
        throw std::runtime_error("GRHSIM snapshot exceeds buffer");
      nonzero_large_memcpy(slot.data.get() + slot.used, data, size);
      slot.used += size;
    };
    dut.save_snapshot(write);
#if GRHSIM_COVERAGE || GRHSIM_DEEP_TRACE
    transfer_history(debug, write, false);
#endif
    return write;
  }

  void snapshot_save(int index) noexcept override {
    for (int i = 0; i < 2; ++i) {
      auto &slot = slots[i];
      if (!slot.used || (index >= 0 && index != i))
        continue;
      auto file = gzopen(slot.path.c_str(), "wb1");
      if (!file) {
        fprintf(stderr, "GRHSIM: cannot open snapshot %s\n", slot.path.c_str());
        continue;
      }
      auto written = gzfwrite(slot.data.get(), 1, slot.used, file);
      if (gzclose(file) != Z_OK || written != slot.used) {
        fprintf(stderr, "GRHSIM: cannot write snapshot %s\n", slot.path.c_str());
        continue;
      }
      Info("save snapshot to %s...\n", slot.path.c_str());
      slot = {};
    }
  }

  std::function<void(void *, size_t)> snapshot_load(const char *path) override {
    std::shared_ptr<gzFile_s> file(gzopen(path, "rb"), gzclose);
    if (!file)
      throw std::runtime_error("Cannot open GRHSIM snapshot");
    auto read = [file](void *data, size_t size) {
      if (gzfread(data, 1, size, file.get()) != size)
        throw std::runtime_error("Truncated GRHSIM snapshot");
    };
    dut.load_snapshot(read);
#if GRHSIM_COVERAGE || GRHSIM_DEEP_TRACE
    transfer_history(debug, read, true);
#endif
    return read;
  }
#endif

  ~GrhsimSim() override {
    if (fork_model == &dut)
      fork_model = nullptr;
  }

#if GRHSIM_COVERAGE
  void save_coverage() const override {
    if (!debug || coverage_path.empty())
      return;
    debug->write_coverage(coverage_path.c_str());
  }
#endif

  void atClone() override {
#if GRHSIM_COVERAGE
    coverage_path.clear();
#endif
    []<class Model>(Model &model) {
      if constexpr (has_fork_hooks<Model>)
        model.resume_after_fork();
    }(dut);
  }

  void configure_debug(const CommonArgs &args) override try {
    if (args.enable_fork) {
      enable_fork(dut);
      if (args.enable_snapshot)
        throw std::runtime_error("Choose either GRHSIM file snapshots or LightSSS");
      if (common_splitview_is_active())
        throw std::runtime_error("Disable splitview with DIFFTEST_SPLITVIEW=0 for LightSSS");
#if GRHSIM_WAVEFORM
      fork_wave_path = args.wave_path;
#endif
    }
    if (args.enable_snapshot || args.snapshot_path) {
      if (!GRHSIM_SNAPSHOT)
        throw std::runtime_error("Snapshot not supported. Build GRHSIM with EMU_SNAPSHOT=1");
#ifndef CONFIG_NO_DIFFTEST
      if (!args.enable_diff)
        throw std::runtime_error("File snapshots require a reference model or a NO_DIFF=1 build");
#endif
    }
    const bool waveform = args.enable_waveform || args.enable_fork;
    if (waveform && args.wave_path && !*args.wave_path)
      throw std::runtime_error("Empty GRHSIM waveform path");
    if (waveform && !GRHSIM_WAVEFORM)
      throw std::runtime_error("Waveform not supported. Build GRHSIM with EMU_TRACE=1 or EMU_TRACE=fst");
    const char *coverage = nullptr;
#if GRHSIM_COVERAGE
    if (args.dump_coverage) {
      const char *path = std::getenv("GRHSIM_COVERAGE_PATH");
      coverage_path = path && *path ? path : debug_path(".grhsim.coverage.dat");
      observer();
      coverage = coverage_path.c_str();
      if (!path || !*path)
        fprintf(stderr, "GRHSIM coverage output: %s\n", coverage);
    }
#endif
#if GRHSIM_COVERAGE || GRHSIM_DEEP_TRACE
    if (has_debug_history<GRHSIM_MODEL> && waveform)
      observer();
#endif
    if (waveform || coverage)
      check_debug_paths(args, coverage);
  } catch (const std::exception &error) {
    debug_error(error);
  }

  GrhsimSim() {
    // init() clears all ports, including reset and the log controls.
    dut.init();
  }

#if GRHSIM_WAVEFORM
  void waveform_init(uint64_t cycles) override {
    waveform_init(cycles, fork_wave_path);
  }

  void waveform_init(uint64_t cycles, const char *filename) override try {
    const std::string path = filename ? filename : debug_path(".fst");
#if GRHSIM_DEEP_TRACE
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
#if GRHSIM_WAVEFORM
    // The rising edge updates the DPI cycle counter.
    if (tracing && should_dump())
      dump_waveform();
#endif
    memory_tick();
    step_uart();
    half_cycle(false);
#if GRHSIM_WAVEFORM
    if (tracing && should_dump_full())
      dump_waveform();
#endif
  }

  void reset_cycle(bool dump) override {
    dut.reset = true;
    half_cycle(true);
#if GRHSIM_WAVEFORM
    if (tracing && dump)
      dump_waveform();
#endif
    half_cycle(false);
#if GRHSIM_WAVEFORM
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
