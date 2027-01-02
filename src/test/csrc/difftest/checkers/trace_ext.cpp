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

#include "trace_ext.h"

#ifdef CONFIG_DIFFTEST_TRACEEXT
#include "refproxy.h"
#include <cinttypes>
#include <cstdio>

// An encoder ingress packet can cover multiple retired instructions. NEMU
// delivers one event per single step, trap, or skip through difftest_trace_ext.

//   NEMU retirement / trap events          DUT encoder packets
//                |                                  |
//                v                                  v
//           [refEvents]                      [tracePackets]
//                |                                  |
//                +---------------+------------------+
//                                v
//         Both queues nonempty and enough REF events
//                    for the front DUT packet?
//                    | no                  | yes
//                    v                     v
//               Wait for data       Reconstruct DUT PCs
//                                   and compare with REF
//                                          |
//                        mismatch <--------+--------> match
//                    Report and return         Save the matched packet
//                    failure to Difftest       and consume its REF events

namespace {
// Allow latency between the two streams while bounding unmatched data.
constexpr unsigned max_pending = 1024;
constexpr std::size_t packet_history_size = 4;
constexpr unsigned max_itype = 15;

// Only exception and interrupt packets require a separate REF trap event.
enum IType : unsigned {
  Exception = 1,
  Interrupt = 2
};

bool is_trap(unsigned type) {
  return type == Exception || type == Interrupt;
}
} // namespace

bool TraceExtChecker::step(DiffTestState &dut, int hart) {
  // The terminal DUT cycle can leave packets in flight at simulation exit.
  if (dut.trap.hasTrap) {
    return true;
  }
  if (!enq_packet_dut(dut, hart) || !compare(hart)) {
    return false;
  }
  if (refEvents.size() > max_pending || tracePackets.size() > max_pending) {
    fprintf(stderr, "TraceExt streams diverged hart=%d pending_ref=%zu pending_packets=%zu\n", hart, refEvents.size(),
            tracePackets.size());
    print_history(tracePackets.size());
    return false;
  }
  return true;
}

bool TraceExtChecker::enq_packet_ref(RefTraceExtEvent event, RefTraceExtEvent::Kind expected, int hart) {
  // The caller expects one event for this REF operation. An empty slot or an
  // overflow leaves a gap in the stream used to align subsequent DUT packets.
  if (event.kind != expected) {
    const char *reason = "unexpected event kind";
    if (event.kind == RefTraceExtEvent::None) {
      reason = "missing event";
    } else if (event.kind == RefTraceExtEvent::Overflow) {
      reason = "pending event overflow";
    }
    fprintf(stderr, "TraceExt REF stream mismatch hart=%d (%s) kind=%u expected_kind=%u\n", hart, reason, event.kind,
            expected);
    print_history(tracePackets.size());
    return false;
  }
  if (hasNextPc && event.pc != expectedNextPc) {
    fprintf(stderr, "TraceExt REF stream mismatch hart=%d pc=%#" PRIx64 " expected_pc=%#" PRIx64 "\n", hart, event.pc,
            expectedNextPc);
    print_history(tracePackets.size());
    return false;
  }
  expectedNextPc = event.next_pc;
  hasNextPc = true;
  refEvents.push_back(event);
  return true;
}

bool TraceExtChecker::enq_packet_dut(DiffTestState &dut, int hart) {
  // The oldest packets occupy the lowest slots. A trap terminates this batch.
  bool end_of_packets = false;
  for (unsigned i = 0; i < CONFIG_DIFF_TRACE_EXT_WIDTH; ++i) {
    auto &packet = dut.trace_ext[i];
    if (!packet.valid) {
      end_of_packets = true;
      continue;
    }
    if (end_of_packets) {
      report_packet_error(hart, packet, "valid packet follows an empty slot or a trap", nullptr, tracePackets.size());
      return false;
    }
    if (packet.addressWidth == 0 || packet.addressWidth > 64 || packet.itype > max_itype ||
        (packet.iretire == 0 && !is_trap(packet.itype)) || (packet.iretire != 0 && packet.ilastsize > 1)) {
      report_packet_error(hart, packet, "invalid packet fields", nullptr, tracePackets.size());
      return false;
    }
    end_of_packets = is_trap(packet.itype);
    tracePackets.push_back(packet);
    packet.valid = 0;
  }
  return true;
}

bool TraceExtChecker::compare(int hart) {
  while (!tracePackets.empty() && !refEvents.empty()) {
    const auto &packet = tracePackets.front();
    const bool trap = is_trap(packet.itype);
    size_t retire_count = 0;
    unsigned remaining_bytes = 2U * packet.iretire;

    // Find the complete reference span before comparing or consuming either queue.
    while (remaining_bytes != 0) {
      if (retire_count == refEvents.size()) {
        return true;
      }
      const auto &event = refEvents[retire_count];
      if ((event.kind != RefTraceExtEvent::Retire && event.kind != RefTraceExtEvent::Skip) ||
          (event.size != 2 && event.size != 4) || event.size > remaining_bytes) {
        report_packet_error(hart, packet, "iretire does not cover whole instructions", &event);
        return false;
      }
      remaining_bytes -= event.size;
      ++retire_count;
    }
    if (trap) {
      // The trap follows the retirement span and contributes no retired bytes.
      if (retire_count == refEvents.size()) {
        return true;
      }
      const auto &event = refEvents[retire_count];
      const auto expected = packet.itype == Exception ? RefTraceExtEvent::Exception : RefTraceExtEvent::Interrupt;
      if (event.kind != expected) {
        report_packet_error(hart, packet, "expected a matching trap boundary", &event);
        return false;
      }
    }

    if (!compare_pcs(hart, packet, retire_count)) {
      return false;
    }

    // Save only consumed packets so a comparison failure sees its predecessors.
    if (packetHistory.size() == packet_history_size) {
      packetHistory.pop_front();
    }
    packetHistory.push_back(packet);
    refEvents.erase(refEvents.begin(), refEvents.begin() + retire_count + trap);
    tracePackets.pop_front();
  }
  return true;
}

bool TraceExtChecker::compare_pcs(int hart, const DifftestTraceExt &packet, size_t retire_count) const {
  // Compare only the address bits carried by the encoder interface.
  const uint64_t mask = UINT64_MAX >> (64 - packet.addressWidth);
  auto report_pc_error = [&](const char *reason, uint64_t dut_pc, uint64_t ref_pc) {
    fprintf(stderr, "TraceExt mismatch hart=%d (%s) reconstructed_dut_pc=%#" PRIx64 " ref_pc=%#" PRIx64 "\n", hart,
            reason, dut_pc & mask, ref_pc & mask);
    print_history(0);
    print_packet(packet);
  };

  // iretire describes the whole span. Use REF sizes for the PCs inside it.
  uint64_t pc = packet.iaddr;
  for (size_t i = 0; i < retire_count; ++i) {
    const auto &event = refEvents[i];
    if ((pc & mask) != (event.pc & mask)) {
      report_pc_error("retirement PC differs", pc, event.pc);
      return false;
    }
    pc += event.size;
  }
  // The packet also independently locates the last retired instruction.
  if (retire_count != 0) {
    const uint64_t last_pc = packet.iaddr + 2U * packet.iretire - 2U * (packet.ilastsize + 1U);
    const uint64_t ref_last_pc = refEvents[retire_count - 1].pc;
    if ((last_pc & mask) != (ref_last_pc & mask)) {
      report_pc_error("last retirement PC differs", last_pc, ref_last_pc);
      return false;
    }
  }
  // Compare the exception EPC at the end of the retirement span.
  if (packet.itype == Exception && (pc & mask) != (refEvents[retire_count].pc & mask)) {
    report_pc_error("exception PC differs", pc, refEvents[retire_count].pc);
    return false;
  }
  return true;
}

void TraceExtChecker::report_packet_error(int hart, const DifftestTraceExt &packet, const char *reason,
                                          const RefTraceExtEvent *event, std::size_t pending_before) const {
  fprintf(stderr, "TraceExt mismatch hart=%d (%s)\n", hart, reason);
  if (event) {
    fprintf(stderr, "  REF pc=%#" PRIx64 " next_pc=%#" PRIx64 " size=%u kind=%u\n", event->pc, event->next_pc,
            event->size, event->kind);
  }
  print_history(pending_before);
  print_packet(packet);
}

void TraceExtChecker::print_history(std::size_t pending_before) const {
  // Input errors can have earlier packets still waiting to be compared.
  // At a comparison failure, the offending packet is already at the head.
  const auto matched = packetHistory.size();
  const auto total = matched + pending_before;
  const auto first = total > packet_history_size ? total - packet_history_size : 0;
  for (auto i = first; i < total; ++i) {
    const auto &packet = i < matched ? packetHistory[i] : tracePackets[i - matched];
    print_packet(packet);
  }
}

void TraceExtChecker::print_packet(const DifftestTraceExt &packet) {
  fprintf(stderr, "  iaddr=%#" PRIx64 " iretire=%u ilastsize=%u itype=%u\n", packet.iaddr, packet.iretire,
          packet.ilastsize, packet.itype);
}

bool RefProxy::enable_trace_ext() {
  // A null event pointer starts capture and clears the REF pending slot.
  return ref_trace_ext && ref_trace_ext(nullptr, 0);
}

bool RefProxy::capture_trace_ext(RefTraceExtEvent::Kind expected, int hart, unsigned skip_size) {
  // Read the slot after a REF step or trap. For a skip, pass the instruction
  // length so the callback records the current PC before skip_one advances it.
  RefTraceExtEvent event{};
  ref_trace_ext(&event, skip_size);
  return trace_ext.enq_packet_ref(event, expected, hart);
}
#endif // CONFIG_DIFFTEST_TRACEEXT
