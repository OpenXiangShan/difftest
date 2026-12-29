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

#include "signals.h"
#include "common.h"
#include "splitview.h"
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <pthread.h>
#include <unistd.h>

std::atomic<int> signal_num(0);
static_assert(ATOMIC_INT_LOCK_FREE == 2, "signal_num must be lock-free");

namespace {

using FastExitCheck = bool (*)();

std::atomic<bool> g_graceful_sigterm(false);
static_assert(ATOMIC_BOOL_LOCK_FREE == 2, "g_graceful_sigterm must be lock-free");
std::atomic<bool> g_exit_handlers_registered(false);
std::atomic<FastExitCheck> g_fast_exit_check(nullptr);
static_assert(ATOMIC_POINTER_LOCK_FREE == 2, "g_fast_exit_check must be lock-free");
std::atomic_flag g_graceful_handling = ATOMIC_FLAG_INIT;
std::atomic_flag g_fatal_handling = ATOMIC_FLAG_INIT;

void write_stderr(const char *msg, size_t len) {
  ssize_t ignored = write(STDERR_FILENO, msg, len);
  (void)ignored;
}

template <size_t N> void write_stderr_literal(const char (&msg)[N]) {
  write_stderr(msg, N - 1);
}

void write_fatal_signal_msg(int signo) {
  switch (signo) {
    case SIGABRT:
      write_stderr_literal("[difftest] fatal signal SIGABRT captured; exiting without heap cleanup\n");
      break;
    case SIGSEGV:
      write_stderr_literal("[difftest] fatal signal SIGSEGV captured; exiting without heap cleanup\n");
      break;
    case SIGBUS: write_stderr_literal("[difftest] fatal signal SIGBUS captured; exiting without heap cleanup\n"); break;
    default: write_stderr_literal("[difftest] fatal signal captured; exiting without heap cleanup\n"); break;
  }
}

sigset_t make_signal_mask(bool include_fatal) {
  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGINT);
  sigaddset(&mask, SIGTERM);
  if (include_fatal) {
    sigaddset(&mask, SIGABRT);
    sigaddset(&mask, SIGSEGV);
    sigaddset(&mask, SIGBUS);
  }
  return mask;
}

void install_action(int signo, void (*handler)(int), const sigset_t &mask, int flags = 0, const char *name = nullptr) {
  struct sigaction action {};
  action.sa_handler = handler;
  action.sa_mask = mask;
  action.sa_flags = flags;
  if (sigaction(signo, &action, nullptr) != 0 && name != nullptr) {
    Info("\ncan't catch %s\n", name);
  }
}

void unified_signal_handler(int signo) {
  const int saved_errno = errno;

  if (FastExitCheck check = g_fast_exit_check.load(std::memory_order_acquire)) {
    if (check()) {
      _Exit(128 + signo);
    }
  }

  const bool graceful = signo == SIGINT || (signo == SIGTERM && g_graceful_sigterm.load(std::memory_order_acquire));
  if (graceful) {
    if (!g_exit_handlers_registered.load(std::memory_order_acquire)) {
      if (signo == SIGINT) {
        write_stderr_literal("[common] SIGINT captured\n");
      } else if (signo == SIGTERM) {
        write_stderr_literal("[common] SIGTERM captured\n");
      }
    }
    const bool already_requested = (signal_num.load(std::memory_order_acquire) != 0) ||
                                   g_graceful_handling.test_and_set(std::memory_order_acq_rel);
    if (already_requested) {
      common_splitview_force_cleanup();
      signals_reraise(signo);
    }
    if (signo == SIGTERM) {
      common_splitview_request_detach();
    } else {
      common_splitview_request_finish();
    }
    signal_num.store(signo, std::memory_order_release);
    errno = saved_errno;
    return;
  }

  // Fatal or non-graceful signals (SIGABRT/SIGSEGV/SIGBUS, or non-opt-in SIGTERM):
  // Never call difftest_finish() or touch heap/stdio/destructors in signal context.
  if (g_fatal_handling.test_and_set(std::memory_order_acq_rel)) {
    _Exit(128 + signo);
  }
  common_splitview_force_cleanup();
  if (signo != SIGTERM) {
    write_fatal_signal_msg(signo);
  }
  signals_reraise(signo);
}

} // namespace

[[noreturn]] void signals_reraise(int signo) {
  struct sigaction dfl {};
  dfl.sa_handler = SIG_DFL;
  sigemptyset(&dfl.sa_mask);
  sigaction(signo, &dfl, nullptr);

  sigset_t unblock;
  sigemptyset(&unblock);
  sigaddset(&unblock, signo);
  pthread_sigmask(SIG_UNBLOCK, &unblock, nullptr);

  raise(signo);
  _exit(128 + signo);
}

void signals_init() {
  signal_num.store(0, std::memory_order_relaxed);
  g_graceful_sigterm.store(false, std::memory_order_relaxed);
  g_exit_handlers_registered.store(false, std::memory_order_relaxed);
  g_fast_exit_check.store(nullptr, std::memory_order_relaxed);
  g_graceful_handling.clear(std::memory_order_relaxed);
  g_fatal_handling.clear(std::memory_order_relaxed);

  // Set up SIGINT handler (graceful SIGTERM is opt-in per backend).
  install_action(SIGINT, unified_signal_handler, make_signal_mask(false), 0, "SIGINT");
}

void signals_register_exit(bool (*fast_exit_check)()) {
  g_fast_exit_check.store(fast_exit_check, std::memory_order_release);
  g_exit_handlers_registered.store(true, std::memory_order_release);

  const sigset_t mask = make_signal_mask(true);
  install_action(SIGINT, unified_signal_handler, mask);
  install_action(SIGTERM, unified_signal_handler, mask);
  install_action(SIGABRT, unified_signal_handler, mask, SA_RESETHAND);
  install_action(SIGSEGV, unified_signal_handler, mask, SA_RESETHAND);
  install_action(SIGBUS, unified_signal_handler, mask, SA_RESETHAND);
}

void signals_enable_sigterm() {
  g_graceful_sigterm.store(true, std::memory_order_release);
  struct sigaction prev {};
  if (sigaction(SIGTERM, nullptr, &prev) == 0 && prev.sa_handler == SIG_DFL) {
    install_action(SIGTERM, unified_signal_handler, make_signal_mask(false), 0, "SIGTERM");
  }
}
