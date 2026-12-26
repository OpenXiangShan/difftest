/***************************************************************************************
* Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
* Copyright (c) 2026 Institute of Computing Technology, Chinese Academy of Sciences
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

#ifndef DIFFTEST_TRACE_EXT_H
#define DIFFTEST_TRACE_EXT_H

#include "difftest-state.h"

#ifdef CONFIG_DIFFTEST_TRACEEXT
#if defined(CONFIG_DIFFTEST_FAST_REF) || defined(CONFIG_DIFFTEST_REPLAY) || defined(CONFIG_DIFFTEST_SQUASH)
#error "TraceExt checking requires the regular per-instruction reference path"
#endif // CONFIG_DIFFTEST_FAST_REF || CONFIG_DIFFTEST_REPLAY || CONFIG_DIFFTEST_SQUASH
#include <cstddef>
#include <cstdint>
#include <deque>

// ABI of the NEMU difftest_trace_ext callback. Keep the field layout and
// event kind values synchronized with NEMU's include/cpu/trace-ext.h.
//
// ref_state_t holds the architectural snapshot exchanged by difftest_regcpy.
// REF retirement, trap, and skip events record what happened between snapshots.
// Drain each event before another REF operation can overflow the pending slot.
// This stream preserves intermediate PCs when a DUT packet covers multiple
// retired instructions.
struct RefTraceExtEvent {
  enum Kind : uint8_t {
    None,      // The REF has no pending event.
    Retire,    // The REF retired an instruction.
    Exception, // The REF took a synchronous exception.
    Interrupt, // The REF took an interrupt.
    Skip,      // Preserve the PC and size of an instruction skipped in the REF.
    Overflow   // The REF dropped an event because its pending slot was occupied.
  };

  uint64_t pc;      // Instruction PC or trap EPC.
  uint64_t next_pc; // Next REF PC, including the handler address for a trap.
  uint64_t cause;   // Trap cause from the selected cause CSR.
  uint64_t tval;    // Trap value from the selected trap-value CSR.
  uint32_t instr;   // Decoded instruction bits for a retirement event.
  uint8_t size;     // Instruction length in bytes for retirement and skip events.
  uint8_t priv;     // Privilege before execution, trap entry, or skip.
  uint8_t taken;    // Actual conditional branch outcome on retirement.
  Kind kind;
};
static_assert(sizeof(RefTraceExtEvent) == 40);

class TraceExtChecker {
public:
  // Queue DUT encoder ingress packets and compare the available prefix.
  // Log a Trace error before returning false to the Difftest abort path.
  bool step(DiffTestState &dut, int hart);

  // Validate and queue the event read immediately after a REF operation.
  bool enq_packet_ref(RefTraceExtEvent event, RefTraceExtEvent::Kind expected, int hart);

private:
  bool enq_packet_dut(DiffTestState &dut, int hart);
  bool compare(int hart);
  bool compare_pcs(int hart, const DifftestTraceExt &packet, std::size_t retire_count) const;
  void report_packet_error(int hart, const DifftestTraceExt &packet, const char *reason,
                           const RefTraceExtEvent *event = nullptr, std::size_t pending_before = 0) const;
  void print_history(std::size_t pending_before) const;
  static void print_packet(const DifftestTraceExt &packet);

  // Architectural events and encoder packets arrive at different times.
  std::deque<RefTraceExtEvent> refEvents;
  std::deque<DifftestTraceExt> tracePackets;

  // The last four matched packets precede the pending DUT queue in ingress order.
  std::deque<DifftestTraceExt> packetHistory;

  // Check the REF PC stream at capture time, even if the DUT packet is delayed.
  uint64_t expectedNextPc = 0;
  bool hasNextPc = false;
};
#endif // CONFIG_DIFFTEST_TRACEEXT

#endif // DIFFTEST_TRACE_EXT_H
