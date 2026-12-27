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

#include "refdrive_trace.h"
#include "difftest.h"
#include <atomic>
#include <memory>
#include <stdexcept>
#include <unistd.h>

static std::unique_ptr<DiffTrace<RefDriveTraceEntry>> recorder;
static bool initialized = false;
static bool write_failed = false;
#ifdef CONFIG_DIFFTEST_FORK_REF
static std::atomic<uint64_t> recorded{0};
#endif
static std::atomic<bool> finished{false};
static pid_t recorder_pid = 0;

void difftest_refdrive_trace_configure(const CommonArgs &args) {
  if (!args.refdrive_trace_name)
    return;
#ifndef CONFIG_REF_DRIVE
  if (args.refdrive_trace_is_read)
    throw std::runtime_error("Use ref-drive to load RefDriveTrace");
#endif
  if (!args.enable_diff)
    throw std::runtime_error("RefDriveTrace requires differential testing");
  if (NUM_CORES != 1 || args.enable_fork || args.gcpt_restore || args.snapshot_path || args.image_as_footprints ||
      args.cst_file || args.copy_ram_offset)
    throw std::runtime_error("RefDriveTrace requires a single core booting from its original image");
#ifdef CONFIG_DIFFTEST_REPLAY
  throw std::runtime_error("RefDriveTrace does not support RTL replay/REF rollback");
#endif
  if (args.refdrive_trace_is_read)
    return;
  recorder.reset(new DiffTrace<RefDriveTraceEntry>(args.refdrive_trace_name, false, RefDriveTraceEntry::PER_FILE));
  recorder_pid = getpid();
  initialized = write_failed = false;
  finished = false;
#ifdef CONFIG_DIFFTEST_FORK_REF
  recorded = 0;
#endif
}

bool difftest_refdrive_trace_pending() {
  // Forked REF workers inherit the recorder; only the creating process may write or wait for it.
  return recorder && recorder_pid == getpid() && !finished;
}

#ifdef CONFIG_DIFFTEST_FORK_REF
uint64_t difftest_refdrive_trace_windows() {
  return recorded.load(std::memory_order_acquire);
}
#endif
void difftest_refdrive_trace_dump(int step) {
#if CONFIG_DIFFTEST_ZONESIZE > 1
  difftest_switch_zone();
#endif
  for (int i = 0; i < step && difftest_refdrive_trace_pending(); i++) {
    difftest_set_dut();
#ifdef CONFIG_DIFFTEST_FAST_REF
    for (int c = 0; c < NUM_CORES; c++)
      difftest[c]->discard_fast_events();
#endif
  }
}

void difftest_refdrive_trace_record(const DiffTestState &dut) {
  if (!difftest_refdrive_trace_pending() || (!initialized && !dut.commit[0].valid))
    return;
  RefDriveTraceEntry entry;
  entry.state = RefDriveState(dut);
  entry.terminal = dut.trap.hasTrap;
#ifdef CONFIG_DIFFTEST_CRITICALERROREVENT
  entry.terminal |= bool(dut.critical_error.valid);
#endif
  if (recorder->append(&entry)) {
    write_failed = true;
    finished = true;
    return;
  }
  initialized = true;
#ifdef CONFIG_DIFFTEST_FORK_REF
  // Only the recorder advances this count. Exclude the synthetic terminal.
  recorded.store(recorded.load(std::memory_order_relaxed) + 1, std::memory_order_release);
#endif
  finished = entry.terminal;
}

bool difftest_refdrive_trace_finish() {
  if (!recorder || recorder_pid != getpid())
    return !write_failed;
  if (!finished) {
    RefDriveTraceEntry entry;
    entry.terminal = true;
    if (recorder->append(&entry))
      write_failed = true;
  }
  if (!write_failed && recorder->flush())
    write_failed = true;
  finished = true;
  recorder.reset();
  return !write_failed;
}
