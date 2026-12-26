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
#ifndef DIFFTEST_FORK_REF_H
#define DIFFTEST_FORK_REF_H

#ifdef CONFIG_DIFFTEST_FORK_REF
class Difftest;
#include <cstdint>

bool difftest_ref_fork_enabled();
bool difftest_ref_fork_is_child();
bool difftest_ref_fork_draining();
// Start before threads: 0 supervisor, 1 leader, -1 failure.
int difftest_ref_fork_start(uint64_t interval_ms);
void difftest_ref_fork_leader_exit(int result);
int difftest_ref_fork_prepare(Difftest *self);
int difftest_ref_fork_check(Difftest *self);
void difftest_ref_fork_publish(Difftest *self);
// Called for a short execution or a failed FPGA endpoint during capture.
// Seal retained DUT windows and pause for the ordered SLOW checker.
void difftest_ref_fork_fast_error(bool include_current_window, bool terminal = false);
int difftest_ref_fork_finish(bool bounded = false);
uint64_t difftest_ref_fork_checked_cycle();
bool difftest_ref_fork_bounded_endpoint();
int difftest_ref_fork_idle();
void difftest_ref_fork_abort_child();

#endif
#endif
