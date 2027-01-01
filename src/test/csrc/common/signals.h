/***************************************************************************************
* Copyright (c) 2027 Beijing Institute of Open Source Chip (BOSC)
* Copyright (c) 2027 Institute of Computing Technology, Chinese Academy of Sciences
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

#ifndef __SIGNALS_H
#define __SIGNALS_H

#include <atomic>

extern std::atomic<int> signal_num;

void signals_init();
void signals_register_exit(bool (*fast_exit_check)() = nullptr);
void signals_enable_sigterm();
[[noreturn]] void signals_reraise(int signo);

#endif // __SIGNALS_H
