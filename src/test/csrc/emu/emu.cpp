/***************************************************************************************
* Copyright (c) 2020-2025 Institute of Computing Technology, Chinese Academy of Sciences
* Copyright (c) 2020-2021 Peng Cheng Laboratory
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

#include "emu.h"
#include "compress.h"
#include "device.h"
#include "flash.h"
#include "lightsss.h"
#include "ram.h"
#include "remote_bitbang.h"
#include "sdcard.h"
#include <chrono>
#include <cstdlib>
#include <getopt.h>
#include <signal.h>
#include <sys/resource.h>
#ifndef CONFIG_NO_DIFFTEST
#include "difftest.h"
#include "goldenmem.h"
#include "refproxy.h"
#endif // CONFIG_NO_DIFFTEST
#ifdef ENABLE_RUNHEAD
#include "runahead.h"
#endif
#ifdef ENABLE_CHISEL_DB
#include "chisel_db.h"
#endif
#ifdef ENABLE_IPC
#include <sys/stat.h>
#endif
#ifdef PLUGIN_SIMFRONTEND
#include "simfrontend.h"
#endif // PLUGIN_SIMFRONTEND

extern remote_bitbang_t *jtag;

namespace {

uint64_t parse_env_u64(const char *name, uint64_t default_value = 0) {
  const char *value = std::getenv(name);
  if (value == nullptr || value[0] == '\0') {
    return default_value;
  }
  char *end = nullptr;
  const unsigned long long parsed = std::strtoull(value, &end, 10);
  if (end == value) {
    return default_value;
  }
  return static_cast<uint64_t>(parsed);
}

bool env_flag(const char *name) {
  const char *value = std::getenv(name);
  return value != nullptr && value[0] != '\0' && value[0] != '0';
}

uint64_t steady_now_us() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

} // namespace

Emulator::Emulator(int argc, const char *argv[])
    : dut_ptr(new SIMULATOR), cycles(0), trapCode(STATE_RUNNING), elapsed_time(uptime()) {

#ifdef VERILATOR
#if !defined(VERILATOR_VERSION_INTEGER) || VERILATOR_VERSION_INTEGER < 5026000
  // Large designs may cause segmentation fault due to stack overflow.
  // Legacy versions of Verilator do not automatically set the stack size.
  // Therefore, we set it manually here with a default value.
  const size_t EMU_STACK_SIZE = 32 * 1024 * 1024;
  struct rlimit rlim;
  getrlimit(RLIMIT_STACK, &rlim);
  rlim.rlim_cur = EMU_STACK_SIZE;
  if (setrlimit(RLIMIT_STACK, &rlim)) {
    printf("[warning] cannot set stack size. Large designs may cause SIGSEGV.\n");
  }
#endif
#endif // VERILATOR

  args = parse_args(argc, argv);
#ifdef CONFIG_NO_DIFFTEST
  args.enable_diff = false;
  Info("[DIFFTEST_MODE] disabled (CONFIG_NO_DIFFTEST): collection=off checking=off\n");
#endif
  progress_trace_interval_cycles = parse_env_u64("EMU_PROGRESS_EVERY_CYCLES", 0);
  progress_trace_enabled = progress_trace_interval_cycles != 0;
  next_progress_trace_cycle = progress_trace_interval_cycles;
  runtime_profile_enabled = env_flag("EMU_RUNTIME_PROFILE");
  phase_timing_enabled = env_flag("EMU_PHASE_TIMING");
#if defined(GSIM_RUNTIME_PROFILE) || defined(GRHSIM)
  dut_ptr->set_runtime_profile_enabled(runtime_profile_enabled);
#endif
  if (args.max_cycles == static_cast<uint64_t>(-1)) {
    Info("max cycles: unlimited\n");
  } else {
    Info("max cycles: %" PRIu64 "\n", args.max_cycles);
  }
  if (progress_trace_enabled) {
    Info("[EMU_PROGRESS] enabled interval=%" PRIu64 " cycles\n", progress_trace_interval_cycles);
  }
  if (phase_timing_enabled) {
    Info("[EMU_PHASE_TIMING] enabled\n");
  }
  if (runtime_profile_enabled) {
    Info("[EMU_RUNTIME_PROFILE] enabled\n");
  }
#ifdef VERILATOR
  Verilated::commandArgs(argc, argv); // Prepare extra args for TLMonitor
#endif

#ifdef ENABLE_CONSTANTIN
  void constantinLoad(const char *cst_file);
  constantinLoad(args.cst_file);
#endif // CONSTANTIN
#ifdef VERILATOR
  // srand
  srand(args.seed);
  srand48(args.seed);
  Verilated::randSeed(args.seed);
  Verilated::randReset(2);
#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
  dut_ptr->set_clock(0);
  dut_ptr->set_accelerator_clock(0);
  dut_ptr->step();
#endif // CONFIG_HAS_ACCELERATOR_CLOCK
#endif // VERILATOR

  // init remote-bitbang
  if (enable_simjtag) {
    jtag_init();
  }
  // init flash
  init_flash(args.flash_bin);

  if (args.enable_waveform) {
    uint64_t waveform_clock = args.enable_waveform_full ? 2 * args.log_begin : args.log_begin;
    if (args.wave_path != NULL) {
      dut_ptr->waveform_init(waveform_clock, args.wave_path);
    } else {
      dut_ptr->waveform_init(waveform_clock);
    }
  }

#ifdef PLUGIN_SIMFRONTEND
  init_sim_frontend(args.instr_trace);
#endif // PLUGIN_SIMFRONTEND

  // init core
  reset_ncycles(args.reset_cycles);

  // init ram
  uint64_t ram_size = DEFAULT_EMU_RAM_SIZE;
  if (args.ram_size) {
    ram_size = parse_ramsize(args.ram_size);
  }
  // footprints
  if (args.image_as_footprints) {
    if (args.linearized_name) {
      simMemory = new LinearizedFootprintsMemory(args.image, ram_size, args.linearized_name);
    } else {
      simMemory = new FootprintsMemory(args.image, ram_size);
    }
  }
  // normal linear memory
  else {
    if (args.footprints_name) {
      simMemory = new MmapMemoryWithFootprints(args.image, ram_size, args.footprints_name, args.random_mem, args.seed);
    } else {
      init_ram(args.image, ram_size, args.random_mem, args.seed);
#ifdef WITH_DRAMSIM3
      dramsim3_init(args.dramsim3_ini, args.dramsim3_outdir);
#endif
#ifdef WITH_MCSIM
      mcsim_backend_init();
#endif
    }
  }

  if (args.gcpt_restore) {
    if (args.overwrite_nbytes_autoset) {
      FILE *fp = fopen(args.gcpt_restore, "rb");
      fseek(fp, 4, SEEK_SET);
      if (fread(&args.overwrite_nbytes, sizeof(uint32_t), 1, fp) != 1) {
        printf("Failed to read overwrite_nbytes from gcpt_restore file %s\n", args.gcpt_restore);
        assert(0);
      }
      fclose(fp);
    }
    overwrite_ram(args.gcpt_restore, args.overwrite_nbytes);
  }

  if (args.copy_ram_offset) {
    copy_ram(args.copy_ram_offset);
  }

#ifdef ENABLE_CHISEL_DB
  init_db(args.dump_db, (args.select_db != NULL), args.select_db);
#endif

  if (args.enable_snapshot || args.snapshot_path) {
    dut_ptr->snapshot_init();

    if (args.snapshot_path) {
      Info("loading from snapshot `%s`...\n", args.snapshot_path);
      snapshot_load(args.snapshot_path);
#ifndef CONFIG_NO_DIFFTEST
      auto cycleCnt = difftest[0]->get_trap_event()->cycleCnt;
      Info("model cycleCnt = %" PRIu64 "\n", cycleCnt);
#endif // CONFIG_NO_DIFFTEST
    }
  }

  // set log time range and log level
  dut_ptr->set_log_begin(args.log_begin);
  dut_ptr->set_log_end(args.log_end);

#ifndef CONFIG_NO_DIFFTEST
  // init difftest
  auto ref_ramsize = args.ram_size ? simMemory->get_size() : 0;
  difftest_init(args.enable_diff, ref_ramsize);

  // init difftest traces
  if (args.trace_name) {
    for (int i = 0; i < NUM_CORES; i++) {
      difftest[i]->set_trace(args.trace_name, args.trace_is_read);
    }
  }
#endif // CONFIG_NO_DIFFTEST

  init_device();

#ifdef ENABLE_RUNAHEAD
  if (args.enable_runahead) {
    runahead_init();
  }
#endif // ENABLE_RUNAHEAD

#ifndef CONFIG_NO_DIFFTEST
#ifdef DEBUG_REFILL
  for (int i = 0; i < NUM_CORES; i++) {
    difftest[i]->set_track_instr(args.track_instr);
  }
#endif
#endif // CONFIG_NO_DIFFTEST

  for (int i = 0; i < NUM_CORES; i++) {
    core_max_instr[i] = args.max_instr;
  }

  //check compiling options for lightSSS
  if (args.enable_fork) {
#ifdef ENABLE_RUNAHEAD
    // Currently, runahead does not work well with fork based snapshot
    assert(!args.enable_runahead);
#endif // ENABLE_RUNAHEAD
    lightsss = new LightSSS;
    FORK_PRINTF("enable fork debugging...\n")
  }

#if VM_COVERAGE == 1
  if (args.dump_coverage) {
    coverage = Verilated::threadContextp()->coveragep();
  }
#endif
}

Emulator::~Emulator() {
  // Simulation ends here, do clean up & display jobs

#if VM_COVERAGE == 1
  // we dump coverage into files at the end
  // since we are not sure when an emu will stop
  // we distinguish multiple dat files by emu start time
  if (args.dump_coverage) {
    save_coverage();
  }
#endif

#ifdef ENABLE_RUNAHEAD
  if (args.enable_runahead) {
    runahead_cleanup(); // remove all checkpoints
  }
#endif // ENABLE_RUNAHEAD

  if (args.enable_fork && !is_fork_child()) {
    bool need_wakeup = trapCode != STATE_GOODTRAP && trapCode != STATE_LIMIT_EXCEEDED && trapCode != STATE_SIG;
    if (need_wakeup) {
      lightsss->wakeup_child(cycles);
    } else {
      lightsss->do_clear();
    }
    delete lightsss;
  }

  // Settle any deferred negedge half-step before stats, snapshots, or walltime stop.
  dut_ptr->flush_deferred_step();

  // warning: this function may still simulate the circuit
  // simulator resources must be released after this function
  display_stats();

#ifndef CONFIG_NO_DIFFTEST
  stats.update(difftest[0]->dut);
#endif // CONFIG_NO_DIFFTEST

  simMemory->display_stats();
  delete simMemory;
  simMemory = nullptr;

#ifndef CONFIG_NO_DIFFTEST
  if (args.enable_diff) {
    goldenmem_finish();
  }
#endif // CONFIG_NO_DIFFTEST
  flash_finish();
#ifndef CONFIG_NO_DIFFTEST
  difftest_finish();
#endif // CONFIG_NO_DIFFTEST

  if (args.enable_snapshot && trapCode != STATE_GOODTRAP && trapCode != STATE_LIMIT_EXCEEDED) {
    dut_ptr->snapshot_save(-1); // save all snapshots
  }

#ifdef ENABLE_CHISEL_DB
  if (args.dump_db) {
    save_db(db_filename());
  }
#endif

  elapsed_time = uptime() - elapsed_time;

  Info(ANSI_COLOR_BLUE "Seed=%d Guest cycle spent: %'" PRIu64
                       " (this will be different from cycleCnt if emu loads a snapshot)\n" ANSI_COLOR_RESET,
       args.seed, cycles);
  Info(ANSI_COLOR_BLUE "Host time spent: %'dms\n" ANSI_COLOR_RESET, elapsed_time);

  if (phase_timing_enabled) {
    const auto runtime_stats = dut_ptr->runtime_stats();
    const uint64_t model_step_us = runtime_stats.modelStepTimeUs;
    const uint64_t single_cycle_other_us =
        phase_timing_single_cycle_us > model_step_us ? phase_timing_single_cycle_us - model_step_us : 0;
    const uint64_t tick_misc_us =
        phase_timing_tick_total_us > phase_timing_single_cycle_us + phase_timing_difftest_us
            ? phase_timing_tick_total_us - phase_timing_single_cycle_us - phase_timing_difftest_us
            : 0;
    Info("[EMU_PHASE_TIMING] tick_total_us=%" PRIu64 " single_cycle_us=%" PRIu64
         " model_step_us=%" PRIu64 " single_cycle_other_us=%" PRIu64
         " difftest_us=%" PRIu64 " tick_misc_us=%" PRIu64 "\n",
         phase_timing_tick_total_us, phase_timing_single_cycle_us, model_step_us, single_cycle_other_us,
         phase_timing_difftest_us, tick_misc_us);
    Info("[EMU_PHASE_TIMING] model_step_count=%" PRIu64 " eval_count=%" PRIu64
         " round1_count=%" PRIu64 " round2_count=%" PRIu64 " total_round_count=%" PRIu64
         " compute_batch_exec_count=%" PRIu64 " commit_batch_exec_count=%" PRIu64
         " touched_state_shadow_count=%" PRIu64 " touched_write_count=%" PRIu64 "\n",
         runtime_stats.modelStepCount, runtime_stats.evalCount, runtime_stats.round1Count,
         runtime_stats.round2Count, runtime_stats.totalRoundCount, runtime_stats.computeBatchExecCount,
         runtime_stats.commitBatchExecCount, runtime_stats.touchedStateShadowCount,
         runtime_stats.touchedWriteCount);
  }
  if (runtime_profile_enabled) {
#if defined(GSIM_RUNTIME_PROFILE) || defined(GRHSIM)
    dut_ptr->dump_runtime_profile();
#endif
  }

  if (enable_simjtag) {
    delete jtag;
  }

  delete dut_ptr;
}

inline void Emulator::reset_ncycles(size_t cycles) {
  if (args.trace_name && args.trace_is_read) {
    return;
  }
  for (int i = 0; i < cycles; i++) {
    dut_ptr->set_reset(1);

#ifdef VERILATOR
    verilator_half_cycle(1);
#elif defined(GRHSIM)
    dut_ptr->set_clock(1);
    dut_ptr->step();
#endif // VERILATOR / GRHSIM

    if (args.enable_waveform && args.enable_waveform_full && args.log_begin == 0) {
      dut_ptr->waveform_tick();
    }

#ifdef VERILATOR
    verilator_half_cycle(0);
#elif defined(GRHSIM)
    dut_ptr->set_clock(0);
    dut_ptr->step();
#endif // VERILATOR / GRHSIM

    if (args.enable_waveform && args.enable_waveform_full && args.log_begin == 0) {
      dut_ptr->waveform_tick();
    }

#ifdef GSIM
    dut_ptr->step();
#endif

    dut_ptr->set_reset(0);

#ifdef GSIM
    dut_ptr->step();
#endif // GSIM
  }
}

inline void Emulator::verilator_half_cycle(unsigned core_clock_level) {
#ifdef VERILATOR
#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
  bool accelerator_edge_at_core_edge = false;
  accelerator_clock_phase += args.core_clock_half_period;
  while (accelerator_clock_phase >= args.accelerator_clock_half_period) {
    accelerator_clock_phase -= args.accelerator_clock_half_period;
    accelerator_clock_level ^= 1;
    dut_ptr->set_accelerator_clock(accelerator_clock_level);

    if (accelerator_clock_phase == 0) {
      // Both clock edges occur at the same simulated time. Update both inputs
      // before a single evaluation to avoid imposing an accelerator-first order.
      dut_ptr->set_clock(core_clock_level);
      dut_ptr->step();
      accelerator_edge_at_core_edge = true;
    } else {
      dut_ptr->step();
    }
  }

  if (!accelerator_edge_at_core_edge) {
    dut_ptr->set_clock(core_clock_level);
    dut_ptr->step();
  }
#else
  dut_ptr->set_clock(core_clock_level);
  dut_ptr->step();
#endif // CONFIG_HAS_ACCELERATOR_CLOCK
#endif // VERILATOR
}

inline void Emulator::single_cycle() {
  if (args.trace_name && args.trace_is_read) {
    goto end_single_cycle;
  }

#ifdef VERILATOR
  verilator_half_cycle(1);
#elif defined(GRHSIM)
  dut_ptr->set_clock(1);
  dut_ptr->step();
#endif // VERILATOR / GRHSIM

  if (args.enable_waveform) {
#if !defined(CONFIG_NO_DIFFTEST) && !defined(CONFIG_DIFFTEST_SQUASH)
    uint64_t cycle = difftest[0]->get_trap_event()->cycleCnt;
#else
    static uint64_t cycle = -1UL;
    cycle++;
#endif
    bool in_range = (args.log_begin <= cycle) && (cycle <= args.log_end);
    if (in_range || force_dump_wave) {
      dut_ptr->waveform_tick();
    }
  }

#ifdef WITH_DRAMSIM3
  dramsim3_step();
#endif
#ifdef WITH_MCSIM
  mcsim_backend_step();
#endif

#ifdef GSIM
  dut_ptr->step();
#endif // GSIM

  dut_ptr->step_uart();

#ifdef VERILATOR
  verilator_half_cycle(0);
#elif defined(GRHSIM)
  dut_ptr->set_clock(0);
  dut_ptr->step();
#endif // VERILATOR / GRHSIM

  if (args.enable_waveform && args.enable_waveform_full) {
#if !defined(CONFIG_NO_DIFFTEST) && !defined(CONFIG_DIFFTEST_MERGE)
    uint64_t cycle = difftest[0]->get_trap_event()->cycleCnt;
#else
    static uint64_t cycle = -1UL;
    cycle++;
#endif
    bool in_range = (args.log_begin <= cycle) && (cycle <= args.log_end);
    if (in_range || force_dump_wave) {
      dut_ptr->waveform_tick();
    }
  }

end_single_cycle:
  cycles++;
}

int Emulator::tick() {
  const uint64_t tick_begin_us = phase_timing_enabled ? steady_now_us() : 0;

#ifdef SHOW_SCREEN
  uint32_t t = uptime();
  if (t - lasttime_poll > 100) {
    poll_event();
    lasttime_poll = t;
  }
#endif

  if (args.enable_fork && is_fork_child() && cycles != 0) {
    if (cycles == lightsss->get_end_cycles()) {
      FORK_PRINTF("checkpoint has reached the main process abort point: %lu\n", cycles)
    }
    if (cycles == lightsss->get_end_cycles() + STEP_FORWARD_CYCLES) {
      trapCode = STATE_ABORT;
      return trapCode;
    }
  }

  // cycle limitation
  bool exceed_cycle_limit = false;
#ifdef CONFIG_NO_DIFFTEST
  static uint64_t max_cycles_initial = 0;
  static bool max_cycles_initialized = false;
  if (!max_cycles_initialized) {
    max_cycles_initial = args.max_cycles;
    max_cycles_initialized = true;
  }
  static uint64_t next_cycle_report = 2000;
  if (cycles >= next_cycle_report) {
    // if (max_cycles_initial == static_cast<uint64_t>(-1)) {
    //   Info("[CYCLE_LIMIT] cycles=%" PRIu64 " max_cycles=unlimited\n", cycles);
    // } else {
    //   Info("[CYCLE_LIMIT] cycles=%" PRIu64 " max_cycles=%" PRIu64 "\n", cycles,
    //        max_cycles_initial);
    // }
    next_cycle_report += 2000;
  }
  exceed_cycle_limit = !args.max_cycles;
#else
  uint64_t max_cycle_cnt = cycles;
  for (int i = 0; i < NUM_CORES; i++) {
    auto trap = difftest[i]->get_trap_event();
    if (trap->cycleCnt > max_cycle_cnt) {
      max_cycle_cnt = trap->cycleCnt;
    }
    if (trap->cycleCnt >= args.max_cycles) {
      exceed_cycle_limit = true;
    }
  }
  if (!exceed_cycle_limit && args.max_cycles != static_cast<uint64_t>(-1) &&
      cycles >= args.max_cycles) {
    exceed_cycle_limit = true;
  }
  static uint64_t next_cycle_report = 10000;
  if (max_cycle_cnt >= next_cycle_report && max_cycle_cnt <= 250000) {
    if (args.max_cycles == static_cast<uint64_t>(-1)) {
      Info("[CYCLE_LIMIT] cycles=%" PRIu64 " max_cycles=unlimited\n", max_cycle_cnt);
    } else {
      Info("[CYCLE_LIMIT] cycles=%" PRIu64 " max_cycles=%" PRIu64 "\n", max_cycle_cnt,
           args.max_cycles);
    }
    fflush(stdout);
    next_cycle_report += 10000;
  }
#endif // CONFIG_NO_DIFFTEST

  if (exceed_cycle_limit) {
    trapCode = STATE_LIMIT_EXCEEDED;
#ifdef FUZZER_LIB
    stats.exit_code = SimExitCode::exceed_limit;
#endif // FUZZER_LIB
    return trapCode;
  }

  // instruction limitation
#ifndef CONFIG_NO_DIFFTEST
  for (int i = 0; i < NUM_CORES; i++) {
    auto trap = difftest[i]->get_trap_event();
    if (trap->instrCnt >= core_max_instr[i]) {
      trapCode = STATE_LIMIT_EXCEEDED;
#ifdef FUZZER_LIB
      stats.exit_code = SimExitCode::exceed_limit;
#endif // FUZZER_LIB
      return trapCode;
    }
  }
#endif // CONFIG_NO_DIFFTEST
  // assertions
  if (assert_count > 0) {
    Info("The simulation stopped. There might be some assertion failed.\n");
    trapCode = STATE_ABORT;
    return trapCode;
  }
  // signals
  if (signal_num != 0) {
    trapCode = STATE_SIG;
  }

  // exit signal: non-zero exit exits the simulation. exit all 1's indicates good.
  uint64_t difftest_exit = dut_ptr->get_difftest_exit();
  if (difftest_exit) {
    if (difftest_exit == -1UL) {
      trapCode = STATE_SIM_EXIT;
    } else {
      Info("The simulation aborted via the top-level exit of 0x%lx.\n", difftest_exit);
      trapCode = STATE_ABORT;
    }
  }

  if (trapCode != STATE_RUNNING) {
    return trapCode;
  }
#ifndef CONFIG_NO_DIFFTEST
  for (int i = 0; i < NUM_CORES; i++) {
    auto trap = difftest[i]->get_trap_event();
    if (trap->instrCnt >= args.warmup_instr) {
      Info("Warmup finished. The performance counters will be dumped and then reset.\n");
      dut_ptr->set_perf_clean(1);
      dut_ptr->set_perf_dump(1);
      args.warmup_instr = -1;
    }
    if (trap->cycleCnt % args.stat_cycles == args.stat_cycles - 1) {
      dut_ptr->set_perf_clean(1);
      dut_ptr->set_perf_dump(1);
    }
#ifdef ENABLE_IPC
    if (trap->instrCnt >= args.ipc_times * args.ipc_interval &&
        args.ipc_last_instr < args.ipc_times * args.ipc_interval) {
      fprintf(args.ipc_file, "%d %f\n", args.ipc_times * args.ipc_interval,
              (float)args.ipc_interval / (cycles - args.ipc_last_cycle));
      args.ipc_times++;
      args.ipc_last_instr = trap->instrCnt;
      args.ipc_last_cycle = cycles;
    }
#endif
    if (args.enable_diff && args.enable_ref_trace) {
      bool is_debug = difftest[i]->proxy->get_debug();
      if (trap->cycleCnt >= args.log_begin && !is_debug) {
        difftest[i]->proxy->set_debug(true);
      }
      if (trap->cycleCnt >= args.log_end && is_debug) {
        difftest[i]->proxy->set_debug(false);
      }
    }
    if (args.enable_commit_trace) {
      bool is_commit_trace = difftest[i]->get_commit_trace();
      if (trap->cycleCnt >= args.log_begin && !is_commit_trace) {
        difftest[i]->set_commit_trace(true);
      }
      if (trap->cycleCnt >= args.log_end && is_commit_trace) {
        difftest[i]->set_commit_trace(false);
      }
    }
  }
#endif // CONFIG_NO_DIFFTEST

  const uint64_t single_cycle_begin_us = phase_timing_enabled ? steady_now_us() : 0;
  single_cycle();
  if (phase_timing_enabled) {
    phase_timing_single_cycle_us += steady_now_us() - single_cycle_begin_us;
  }
#ifdef CONFIG_NO_DIFFTEST
  args.max_cycles--;
#endif // CONFIG_NO_DIFFTEST

  dut_ptr->set_perf_clean(0);
  dut_ptr->set_perf_dump(0);

#ifndef CONFIG_NO_DIFFTEST
  const uint64_t difftest_begin_us = phase_timing_enabled ? steady_now_us() : 0;
  int step = 0;
  if (args.trace_name && args.trace_is_read) {
    step = 1;
    difftest_trace_read();
  } else {
    step = dut_ptr->get_difftest_step();
  }

  static uint64_t stuck_timer = 0;
  if (step) {
    stuck_timer = 0;
  } else {
    stuck_timer++;
    if (stuck_timer >= Difftest::stuck_limit) {
      Info("No difftest check for more than %lu cycles, maybe get stuck.", Difftest::stuck_limit);
      return STATE_ABORT;
    }
  }

  if (args.trace_name && !args.trace_is_read) {
    difftest_trace_write(step);
  }

  trapCode = difftest_nstep(step, args.enable_diff);

  if (trapCode != STATE_RUNNING) {
#ifdef FUZZER_LIB
    if (trapCode == STATE_GOODTRAP) {
      stats.exit_code = SimExitCode::good_trap;
    } else if (trapCode != STATE_FUZZ_COND && trapCode != STATE_SIM_EXIT) {
      stats.exit_code = SimExitCode::bad_trap;
    } else if (stats.exit_code == SimExitCode::unknown) {
      stats.exit_code = SimExitCode::bad_trap;
    }
#endif
    if (phase_timing_enabled) {
      phase_timing_difftest_us += steady_now_us() - difftest_begin_us;
      phase_timing_tick_total_us += steady_now_us() - tick_begin_us;
    }
    return trapCode;
  }
  if (phase_timing_enabled) {
    phase_timing_difftest_us += steady_now_us() - difftest_begin_us;
  }
#endif // CONFIG_NO_DIFFTEST

#ifdef ENABLE_RUNAHEAD
  if (args.enable_runahead) {
    runahead_step();
  }
#endif // ENABLE_RUNAHEAD

  if (args.enable_snapshot) {
    static int snapshot_count = 0;
    uint32_t t = uptime();
    if (trapCode != STATE_GOODTRAP && t - lasttime_snapshot > 1000 * SNAPSHOT_INTERVAL) {
      // save snapshot every 60s
      snapshot_save();
      lasttime_snapshot = t;
      // dump one snapshot to file every 60 snapshots
      snapshot_count++;
      if (snapshot_count == 60) {
        dut_ptr->snapshot_save(0);
        snapshot_count = 0;
      }
    }
  }

#ifdef DEBUG_TILELINK
  if (args.dump_tl_interval != 0) {
    if ((cycles != 0) && (cycles % args.dump_tl_interval == 0)) {
      checkpoint_db(db_filename());
    }
  }
#endif

#ifdef ENABLE_IPC
  fclose(args.ipc_file);
#endif

  if (args.enable_fork) {
    static bool have_initial_fork = false;
    uint32_t timer = uptime();
    // check if it's time to fork a checkpoint process
    if (((timer - lasttime_snapshot > args.fork_interval) || !have_initial_fork) && !is_fork_child()) {
      have_initial_fork = true;
      lasttime_snapshot = timer;
#if !defined(CONFIG_NO_DIFFTEST) && defined(CONFIG_DIFFTEST_AMUCTRLEVENT)
      difftest_mma_flush_all();
      difftest_mma_stop_all();
#endif // !CONFIG_NO_DIFFTEST && CONFIG_DIFFTEST_AMUCTRLEVENT
      switch (lightsss->do_fork()) {
        case FORK_ERROR:
#if !defined(CONFIG_NO_DIFFTEST) && defined(CONFIG_DIFFTEST_AMUCTRLEVENT)
          difftest_mma_start_all();
#endif // !CONFIG_NO_DIFFTEST && CONFIG_DIFFTEST_AMUCTRLEVENT
          return -1;
        case FORK_CHILD: fork_child_init();
        default: break;
      }
#if !defined(CONFIG_NO_DIFFTEST) && defined(CONFIG_DIFFTEST_AMUCTRLEVENT)
      difftest_mma_start_all();
#endif // !CONFIG_NO_DIFFTEST && CONFIG_DIFFTEST_AMUCTRLEVENT
    }
  }

  if (progress_trace_enabled && cycles >= next_progress_trace_cycle) {
#ifndef CONFIG_NO_DIFFTEST
    uint64_t max_cycle_cnt = cycles;
    uint64_t max_instr_cnt = 0;
    uint64_t progress_commit_pc = last_progress_commit_pc[0];
    uint64_t progress_trap_pc = difftest[0]->get_trap_event()->pc;
    int progress_core = 0;
    for (int i = 0; i < NUM_CORES; i++) {
      auto trap = difftest[i]->get_trap_event();
      last_progress_commit_pc[i] = difftest[i]->get_last_commit_pc();
      if (trap->cycleCnt > max_cycle_cnt) {
        max_cycle_cnt = trap->cycleCnt;
      }
      if (trap->instrCnt > max_instr_cnt || (trap->instrCnt == max_instr_cnt && trap->cycleCnt >= max_cycle_cnt)) {
        max_instr_cnt = trap->instrCnt;
        progress_commit_pc = last_progress_commit_pc[i];
        progress_trap_pc = trap->pc;
        progress_core = i;
      }
    }
    Info("[EMU_PROGRESS] host_cycles=%" PRIu64 " model_cycles=%" PRIu64
         " instr=%" PRIu64 " commit_pc=0x%" PRIx64 " trap_pc=0x%" PRIx64 " core=%d host_ms=%u\n",
         cycles, max_cycle_cnt, max_instr_cnt, progress_commit_pc, progress_trap_pc, progress_core,
         uptime() - elapsed_time);
#else
    Info("[EMU_PROGRESS] host_cycles=%" PRIu64 " host_ms=%u\n", cycles, uptime() - elapsed_time);
#endif
    fflush(stdout);
    next_progress_trace_cycle += progress_trace_interval_cycles;
  }

  if (phase_timing_enabled) {
    phase_timing_tick_total_us += steady_now_us() - tick_begin_us;
  }

  return 0;
}

int Emulator::is_finished() {
  return
#ifdef VERILATOR
      Verilated::gotFinish() ||
#endif // VERILATOR
      trapCode != STATE_RUNNING;
}

int Emulator::is_good() {
  return is_good_trap();
}

#if VM_COVERAGE == 1
void Emulator::save_coverage() {
  const char *p = create_noop_filename(".coverage.dat");
  Info("dump coverage data to %s...\n", p);
  coverage->write(p);
}
#endif

void Emulator::trigger_stat_dump() {
  dut_ptr->set_perf_dump(1);
  if (get_args().force_dump_result) {
    dut_ptr->set_log_end(-1);
  }
  single_cycle();
}

void Emulator::display_stats() {
#ifdef CONFIG_NO_DIFFTEST
  Info("[EMU_COMPLETION] reason=%s cycles=%" PRIu64 "\n",
       trapCode == STATE_LIMIT_EXCEEDED ? "cycle-limit" : "other", cycles);
#endif
#ifndef CONFIG_NO_DIFFTEST
  for (int i = 0; i < NUM_CORES; i++) {
    printf("Core %d: ", i);
    uint64_t pc = difftest[i]->get_trap_event()->pc;
    switch (trapCode) {
      case STATE_GOODTRAP:
        eprintf(ANSI_COLOR_GREEN "HIT GOOD TRAP at pc = 0x%" PRIx64 "\n" ANSI_COLOR_RESET, pc);
        break;
      case STATE_BADTRAP: eprintf(ANSI_COLOR_RED "HIT BAD TRAP at pc = 0x%" PRIx64 "\n" ANSI_COLOR_RESET, pc); break;
      case STATE_ABORT: eprintf(ANSI_COLOR_RED "ABORT at pc = 0x%" PRIx64 "\n" ANSI_COLOR_RESET, pc); break;
      case STATE_LIMIT_EXCEEDED:
        eprintf(ANSI_COLOR_YELLOW "EXCEEDING CYCLE/INSTR LIMIT at pc = 0x%" PRIx64 "\n" ANSI_COLOR_RESET,
                difftest[i]->get_last_commit_pc());
        break;
      case STATE_SIG:
        eprintf(ANSI_COLOR_YELLOW "SOME SIGNAL STOPS THE PROGRAM at pc = 0x%" PRIx64 "\n" ANSI_COLOR_RESET, pc);
        break;
      case STATE_SIM_EXIT: eprintf(ANSI_COLOR_YELLOW "EXIT at pc = 0x%" PRIx64 "\n" ANSI_COLOR_RESET, pc); break;
      default: eprintf(ANSI_COLOR_RED "Unknown trap code: %d\n", trapCode);
    }

    difftest[i]->display_stats();

#ifdef TRACE_INFLIGHT_MEM_INST
    runahead[i]->memdep_watcher->print_pred_matrix();
#endif
  }
#endif // CONFIG_NO_DIFFTEST

  if (trapCode != STATE_ABORT) {
    trigger_stat_dump();
  }
}

void Emulator::snapshot_save() {
  auto snapshot_write = dut_ptr->snapshot_take();

  long size = simMemory->get_size();
  snapshot_write(&size, sizeof(size));
  if (!simMemory->as_ptr()) {
    printf("simMemory does not support as_ptr\n");
    assert(0);
  }
  snapshot_write(simMemory->as_ptr(), size);

#ifndef CONFIG_NO_DIFFTEST
  auto diff = difftest[0];
  uint64_t cycleCnt = diff->get_trap_event()->cycleCnt;
  snapshot_write(&cycleCnt, sizeof(cycleCnt));

  auto proxy = diff->proxy;
  snapshot_write(&proxy->state, sizeof(proxy->state));

  char *buf = (char *)mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  proxy->mem_init(PMEM_BASE, buf, size, REF_TO_DUT);
  snapshot_write(buf, size);
  munmap(buf, size);

  uint64_t csr_buf[4096];
  proxy->ref_csrcpy(csr_buf, REF_TO_DUT);
  snapshot_write(&csr_buf, sizeof(csr_buf));
#endif // CONFIG_NO_DIFFTEST

  long sdcard_offset;
  if (fp)
    sdcard_offset = ftell(fp);
  else
    sdcard_offset = 0;
  snapshot_write(&sdcard_offset, sizeof(sdcard_offset));

#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
  // The DUT snapshot restores the accelerator clock pin, but not this scheduler
  // remainder. Persist it so the next half-cycle keeps the saved edge alignment.
  snapshot_write(&accelerator_clock_phase, sizeof(accelerator_clock_phase));
  snapshot_write(&accelerator_clock_level, sizeof(accelerator_clock_level));
#endif // CONFIG_HAS_ACCELERATOR_CLOCK
}

void Emulator::snapshot_load(const char *filename) {
  auto snapshot_read = dut_ptr->snapshot_load(filename);

  long size;
  snapshot_read(&size, sizeof(size));
  assert(size == simMemory->get_size());
  if (!simMemory->as_ptr()) {
    printf("simMemory does not support as_ptr\n");
    assert(0);
  }
  snapshot_read(simMemory->as_ptr(), size);

#ifndef CONFIG_NO_DIFFTEST
  auto diff = difftest[0];
  uint64_t *cycleCnt = &(diff->get_trap_event()->cycleCnt);
  snapshot_read(cycleCnt, sizeof(*cycleCnt));

  auto proxy = diff->proxy;
  snapshot_read(&proxy->state, sizeof(proxy->state));
  proxy->ref_regcpy(&proxy->state, DUT_TO_REF, false);

  char *buf = (char *)mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
  snapshot_read(buf, size);
  proxy->mem_init(PMEM_BASE, buf, size, DUT_TO_REF);
  munmap(buf, size);

  uint64_t csr_buf[4096];
  snapshot_read(&csr_buf, sizeof(csr_buf));
  proxy->ref_csrcpy(csr_buf, DUT_TO_REF);

  // No one uses snapshot when !has_commit, isn't it?
  diff->set_has_commit();
#endif // CONFIG_NO_DIFFTEST

  long sdcard_offset = 0;
  snapshot_read(&sdcard_offset, sizeof(sdcard_offset));

#ifdef CONFIG_HAS_ACCELERATOR_CLOCK
  snapshot_read(&accelerator_clock_phase, sizeof(accelerator_clock_phase));
  unsigned saved_accelerator_clock_level = 0;
  snapshot_read(&saved_accelerator_clock_level, sizeof(saved_accelerator_clock_level));
  accelerator_clock_level = dut_ptr->get_accelerator_clock();
  if (accelerator_clock_phase >= args.accelerator_clock_half_period ||
      saved_accelerator_clock_level != accelerator_clock_level) {
    printf("Invalid accelerator clock snapshot: phase=%" PRIu64 " level=%u, DUT level=%u, half-period=%" PRIu32 "\n",
           accelerator_clock_phase, saved_accelerator_clock_level, accelerator_clock_level,
           args.accelerator_clock_half_period);
    assert(0);
  }
#endif // CONFIG_HAS_ACCELERATOR_CLOCK

  if (fp)
    fseek(fp, sdcard_offset, SEEK_SET);
}

void Emulator::fork_child_init() {
  dut_ptr->atClone();

  FORK_PRINTF("the oldest checkpoint start to dump wave and dump nemu log...\n")

  dut_ptr->waveform_init(args.enable_waveform_full ? 2 * cycles : cycles);
  // override output range config, force dump wave
  force_dump_wave = true;
  args.enable_waveform = true;

#ifndef CONFIG_NO_DIFFTEST
#ifdef ENABLE_SIMULATOR_DEBUG_INFO
  // let simulator print debug info
  for (int i = 0; i < NUM_CORES; i++) {
    difftest[i]->proxy->set_debug(true);
  }
#endif
#endif // CONFIG_NO_DIFFTEST
}
