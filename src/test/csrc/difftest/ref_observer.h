/***************************************************************************************
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
* Copyright (c) 2025-2026 Beijing Institute of Open Source Chip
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

#ifndef DIFFTEST_REF_OBSERVER_H
#define DIFFTEST_REF_OBSERVER_H
#include <cstdint>

class RefProxy;

// Optional simulation observers. They must never modify the normal reference.
void mdp_oracle_ref_init(RefProxy *) __attribute__((weak));
void mdp_oracle_ref_retire(RefProxy *) __attribute__((weak));
void mdp_oracle_ref_invalidate() __attribute__((weak));
void mdp_oracle_ref_event(uint64_t, bool) __attribute__((weak));
void mdp_oracle_ref_sync(RefProxy *) __attribute__((weak));

#endif
