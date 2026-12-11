#ifndef DIFFTEST_LOOPPOINT_DUT_H
#define DIFFTEST_LOOPPOINT_DUT_H
#include "looppoint.h"
namespace looppoint {
// Consume a complete per-hart DUT retirement group without constructing REF.
template <typename DutState>
void observe_dut_group(unsigned hart,DutState &dut,unsigned width){
  for(unsigned slot=0;slot<width;slot++){
    auto &commit=dut.commit[slot];
    if(!commit.valid)continue;
    observe_dut(hart,commit.pc,commit.instr,commit.isRVC?2:4,
                commit.nFused,dut.trap.cycleCnt);
    // DPI buffers retain valid bits until the consumer clears them.
    commit.valid=0;
  }
}
}
#endif
