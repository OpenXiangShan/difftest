/* Copyright (c) 2026 BOSC. Licensed under Mulan PSL v2. */
#ifndef DIFFTEST_CHECKPOINT_HISTORY_H
#define DIFFTEST_CHECKPOINT_HISTORY_H

#include "ref_drive.h"

struct CommonArgs;
struct CheckpointPosition {
  uint64_t window, cycle, instr;
};

bool checkpoint_history_init(const CommonArgs &args, const char *spec);
bool checkpoint_history_enabled();
bool checkpoint_history_accept(uint64_t seq, CheckpointPosition end, pid_t pid, const DifftestStateHash *hash);
[[noreturn]] void checkpoint_history_wait(uint64_t seq, RefProxy *proxy);
bool checkpoint_history_finish(bool export_requested);
#endif
