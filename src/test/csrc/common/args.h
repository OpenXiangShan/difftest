/***************************************************************************************
* Copyright (c) 2025-2026 Beijing Institute of Open Source Chip (BOSC)
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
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

#ifndef __ARGS_H
#define __ARGS_H

#include "common.h"

#if (defined(VM_COVERAGE) && VM_COVERAGE) || (defined(GRHSIM_COVERAGE) && GRHSIM_COVERAGE)
#define CONFIG_EMU_COVERAGE
#endif

#ifdef CONFIG_DIFFTEST_FAST_REF
enum class RefMode {
  SLOW,
  FAST,
  FORK
};
#endif

struct CommonArgs {
#ifdef CONFIG_DIFFTEST_FAST_REF
#ifdef CONFIG_DIFFTEST_FORK_REF
  RefMode ref_mode = RefMode::FORK;
#else
  RefMode ref_mode = RefMode::SLOW;
#endif
#endif
#ifdef CONFIG_DIFFTEST_FORK_REF
  uint64_t ref_fork_interval = 1000; // Milliseconds; CLI accepts seconds.
  unsigned packet_pool_log2 = 22;    // Shared packet slots = 2^packet_pool_log2.
#endif
  uint32_t reset_cycles = 50;
  uint32_t core_clock_half_period = 1;
  uint32_t accelerator_clock_half_period = 1;
  uint32_t seed = 0;
  uint64_t max_cycles = -1;
#ifndef CONFIG_NO_DIFFTEST
  int64_t stuck_check = -1;
#endif
  uint64_t fork_interval = 10000; // default: 10 seconds
  uint64_t max_instr = -1;
  uint64_t warmup_instr = -1;
  uint64_t stat_cycles = -1;
  uint64_t log_begin = 0, log_end = -1;
  uint64_t overwrite_nbytes = 0xe00;
  const char *dramsim3_ini = nullptr;
  uint64_t copy_ram_offset = 0;
  const char *dramsim3_outdir = nullptr;
  const char *splitview_log_path = nullptr;
  bool random_mem = false;
#ifdef DEBUG_REFILL
  uint64_t track_instr = 0;
#endif
#ifdef ENABLE_IPC
  uint64_t ipc_interval;
  FILE *ipc_file;
  uint64_t ipc_last_instr;
  uint64_t ipc_last_cycle;
  uint64_t ipc_times;
#endif
  const char *image = "/dev/zero";
  const char *instr_trace = nullptr;
  const char *gcpt_restore = nullptr;
  const char *snapshot_path = nullptr;
  const char *wave_path = nullptr;
  const char *ram_size = nullptr;
  const char *cst_file = nullptr;
  const char *flash_bin = nullptr;
  const char *select_db = nullptr;
  const char *db_path = nullptr;
  const char *trace_name = nullptr;
  const char *refdrive_trace_name = nullptr;
  bool refdrive_trace_is_read = false;
  const char *footprints_name = nullptr;
  const char *linearized_name = nullptr;
  bool enable_waveform = false;
  bool enable_waveform_full = false;
  bool enable_ref_trace = false;
  bool enable_commit_trace = false;
  bool enable_snapshot = false;
  bool force_dump_result = false;
  bool enable_diff = true;
#ifdef FPGA_HOST
  bool enable_link = true;
  bool sparse_h2c = true;
  bool xdma_batch_read = false;
  uint32_t ila_size = 0;
  const char *take_cpt = nullptr;
#endif
  bool enable_squash = true;
  uint8_t squash_size = 255;
  uint64_t no_squash_after_instr = -1;
  uint32_t cpu_axi_delay = 0;
  uint32_t mma_cpu_threads = 1;
  bool enable_fork = false;
  bool enable_runahead = false;
  bool dump_db = false;
  bool trace_is_read = true;
  bool dump_coverage = false;
  bool image_as_footprints = false;
  bool overwrite_nbytes_autoset = false;
};

CommonArgs parse_args(int argc, const char *argv[]);

#endif // __ARGS_H
