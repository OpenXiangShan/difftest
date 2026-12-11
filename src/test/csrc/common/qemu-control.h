#ifndef LP_QEMU_CONTROL_H
#define LP_QEMU_CONTROL_H
#include <array>
#include <cstdint>
#include <stdexcept>
namespace qemu_control {
enum class Kind {NotControl, Notification, Exit, Invalid};
inline Kind classify(bool active, uint32_t instruction, uint64_t argument) {
  if (!active || (instruction != 0x0000006b && instruction != 0x0005006b)) return Kind::NotControl;
  if (argument == 0) return Kind::Exit;
  if (argument == 0x100 || argument == 0x101 || argument == 0x102) return Kind::Notification;
  return Kind::Invalid;
}
enum class Resolution {None, Waiting, Consumed, Expired, Mismatch};
class State {
  struct Pending {bool valid=false; uint64_t pc=0, cycle=0, argument=0;};
  std::array<Pending, 2> pending_{};
  std::array<Pending, 2> hardware_{};
  std::array<bool, 2> online_{{false, false}};
  uint64_t count_=0;
public:
  void add(unsigned hart, uint64_t pc, uint64_t cycle, uint64_t argument) {
    if (hart >= pending_.size()) throw std::out_of_range("control hart out of range");
    if (classify(true, 0x6b, argument) != Kind::Notification) throw std::invalid_argument("not a known notification");
    if (pending_[hart].valid) throw std::logic_error("notification has no matching hardware trap");
    pending_[hart]={true, pc, cycle, argument};
    if (argument == 0x101) online_[hart]=true;
    if (argument == 0x102) online_[hart]=false;
    ++count_;
  }
  bool consume(unsigned hart, uint64_t pc, uint64_t cycle) {
    if (hart >= pending_.size()) return false;
    auto &p=pending_[hart];
    if (!p.valid || p.pc != pc || p.cycle != cycle) return false;
    p.valid=false;
    return true;
  }
  void latch(unsigned hart, uint64_t pc, uint64_t cycle, uint64_t code) {
    if (hart >= hardware_.size()) throw std::out_of_range("trap hart out of range");
    auto &h=hardware_[hart];
    if (h.valid) throw std::logic_error("overlapping deferred hardware traps");
    h={true,pc,cycle,code};
  }
  Resolution resolve(unsigned hart,uint64_t now) {
    auto &h=hardware_.at(hart);auto &p=pending_.at(hart);
    if (!h.valid) return Resolution::None;
    // Frozen generated difftest_profile.json: InstrCommit delay=3, TrapEvent delay=0.
    constexpr uint64_t commit_delay=3;
    if (p.valid) {
      if(p.pc!=h.pc || p.cycle<h.cycle || p.cycle-h.cycle>commit_delay) return Resolution::Mismatch;
      h.valid=false;p.valid=false;return Resolution::Consumed;
    }
    return now>h.cycle && now-h.cycle>commit_delay ? Resolution::Expired : Resolution::Waiting;
  }
  bool online(unsigned hart) const {return online_.at(hart);}
  uint64_t count() const {return count_;}
};
bool enabled();
void record(unsigned hart, uint64_t pc, uint64_t cycle, uint64_t argument);
int process_trap(unsigned hart,bool valid,uint64_t pc,uint64_t cycle,uint64_t code,bool checked=true);
}
#endif
