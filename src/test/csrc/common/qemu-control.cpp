#include "qemu-control.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
namespace qemu_control {
static State state;
bool enabled() {
  static int active=[] {
    const char *mode=std::getenv("LP_QEMU_CONTROL");
    if (!mode || !mode[0] || !std::strcmp(mode,"off")) return 0;
    if (std::strcmp(mode,"keep-timers")) {
      std::fprintf(stderr,"QEMU_CONTROL_CONFIG_ERROR: expected off or keep-timers\n");
      std::exit(2);
    }
    std::fprintf(stderr,"QEMU_CONTROL_ENABLED timer_policy=keep-timers (DUT and REF timer CSRs unchanged)\n");
    return 1;
  }();
  return active;
}
void record(unsigned hart, uint64_t pc, uint64_t cycle, uint64_t argument) {
  state.add(hart,pc,cycle,argument);
  std::fprintf(stderr,"QEMU_CONTROL_NOTIFY hart=%u pc=0x%llx cycle=%llu signal=0x%llx online=%d timer_policy=keep-timers\n",hart,(unsigned long long)pc,(unsigned long long)cycle,(unsigned long long)argument,state.online(hart));
}
int process_trap(unsigned hart,bool valid,uint64_t pc,uint64_t cycle,uint64_t code,bool checked) {
  if(!checked && enabled()){
    if(!valid)return 0;
    // TrapEvent.code is the trap instruction's precise execution result,
    // not the architectural a0 snapshot after the full retirement group.
    auto kind=classify(true,0x6b,code);
    std::fprintf(stderr,"QEMU_CONTROL_DUT_TRAP hart=%u pc=0x%llx cycle=%llu code=0x%llx differential_checking=false\n",hart,(unsigned long long)pc,(unsigned long long)cycle,(unsigned long long)code);
    if(kind==Kind::Notification)return 1;
    if(kind==Kind::Exit)return 0;
    return -1;
  }
  if (!enabled()) return 0;
  try {
    if (valid) {
      state.latch(hart,pc,cycle,code);
      std::fprintf(stderr,"QEMU_CONTROL_TRAP_DEFERRED hart=%u pc=0x%llx cycle=%llu code=%llu max_commit_delay=3\n",hart,(unsigned long long)pc,(unsigned long long)cycle,(unsigned long long)code);
    }
    auto result=state.resolve(hart,cycle);
    if(result==Resolution::Consumed) {
      std::fprintf(stderr,"QEMU_CONTROL_TRAP_CONSUMED hart=%u action=CONTINUE\n",hart);
      return 1;
    }
    if(result==Resolution::Expired || result==Resolution::Mismatch) {
      std::fprintf(stderr,"QEMU_CONTROL_ERROR: unmatched deferred trap hart=%u cycle=%llu\n",hart,(unsigned long long)cycle);
      return -1;
    }
    return 0;
  } catch(const std::exception &error) {
    std::fprintf(stderr,"QEMU_CONTROL_ERROR: %s\n",error.what());return -1;
  }
}
}
