#ifndef DIFFTEST_LOOPPOINT_H
#define DIFFTEST_LOOPPOINT_H
#include <array>
#include <cstdint>
#include <string>
#include <vector>
#include <utility>
namespace looppoint {
struct Marker { uint64_t pc=0, baseline=0, count=0, target=0; bool taken=false; };
struct Warning {
  std::string code;
  uint64_t cycle=0, pc=0, start_count=0, end_count=0;
  uint64_t observed=0;
  int64_t expected=-1;
};
struct Config {
  unsigned version=2;
  uint64_t cpu_frequency_hz=0;
  uint64_t region=0, app_begin=0, app_end=0, warmup_regions=0;
  Marker start, end;
  std::string output;
  bool effective_diagnostics=false;
  bool boundary_warning_only=false;
  double effective_work_tolerance=0.01;
  std::string diagnostic_output;
  std::vector<std::pair<uint64_t,uint64_t>> effective_excluded;
  std::string effective_diagnostic_error;
  int64_t expected_warmup_effective=-1,expected_measurement_effective=-1;
};
class Tracker {
public:
  explicit Tracker(const Config &config);
  void retire(unsigned hart,uint64_t pc,uint64_t next_pc,uint64_t cycle,int privilege=-1);
  void fail(const std::string &why);
  void finish_group();
  void finish_run();
  bool boundary_invalid() const{return boundary_invalid_;}
  bool start_seen() const{return start_seen_;}
  bool end_seen() const{return end_seen_;}
  const std::vector<Warning> &warnings() const{return warnings_;}
  uint64_t measured_all(unsigned h) const{return end_snapshot_all[h]-start_snapshot_all[h];}
  uint64_t measured_app(unsigned h) const{return end_snapshot_app[h]-start_snapshot_app[h];}
  std::array<uint64_t,2> all_retired{{0,0}},start_snapshot_all{{0,0}},end_snapshot_all{{0,0}};
  std::array<uint64_t,2> start_snapshot_app{{0,0}},end_snapshot_app{{0,0}};
  uint64_t measured_effective(unsigned h) const{return end_snapshot_effective[h]-start_snapshot_effective[h];}
  uint64_t measured_filtered(unsigned h) const{return end_snapshot_filtered[h]-start_snapshot_filtered[h];}
  bool effective_available() const{return config.version==3&&config.effective_diagnostics&&config.effective_diagnostic_error.empty();}
  std::array<uint64_t,2> effective_retired{{0,0}},filtered_retired{{0,0}},effective_unknown{{0,0}};
  std::array<uint64_t,2> start_snapshot_effective{{0,0}},end_snapshot_effective{{0,0}};
  std::array<uint64_t,2> start_snapshot_filtered{{0,0}},end_snapshot_filtered{{0,0}};
  std::array<uint64_t,2> start_snapshot_unknown{{0,0}},end_snapshot_unknown{{0,0}};
  bool restore_started() const{return restore_started_;}
  bool measuring() const{return measuring_;}
  bool pending() const{return pending_;}
  bool failed() const{return !error_.empty();}
  bool success() const{return pending_&&!failed()&&!boundary_invalid_;}
  uint64_t measurement_cycle() const{return measurement_cycle_;}
  uint64_t end_cycle() const{return end_cycle_;}
  uint64_t restore_cycle() const{return restore_cycle_;}
  uint64_t measurement_elapsed() const{return end_cycle_-measurement_cycle_;}
  uint64_t warmup_elapsed() const{return measurement_cycle_-restore_cycle_;}
  uint64_t overshoot() const{return overshoot_;}
  uint64_t retired() const{return retired_;}
  uint64_t count_start() const{return start_count_;}
  uint64_t count_end() const{return end_count_;}
  uint64_t app_retired() const{return app_retired_;}
  std::array<uint64_t,2> last_pc{{0,0}};
  std::string diagnostic() const;
  bool consume_start();
  const std::string &error() const{return error_;}
  const Config config;
  std::array<uint64_t,2> hart_retired{{0,0}},measurement_baseline{{0,0}},first_cycle{{0,0}},first_pc{{0,0}};
  std::array<bool,2> hart_started{{false,false}};
private:
  void start_measurement(uint64_t cycle);
  void warn(const char *code,uint64_t cycle,uint64_t pc=0,uint64_t observed=0,int64_t expected=-1);
  void boundary_issue(const char *code,const char *message,uint64_t cycle=0,uint64_t pc=0);
  void check_work(bool warm,bool completed,uint64_t cycle);
  bool boundary_invalid_=false,start_seen_=false,end_seen_=false,run_finished_=false;
  uint64_t last_cycle_=0;
  std::vector<Warning> warnings_;
  void retire_v3(unsigned hart,uint64_t pc,uint64_t next,uint64_t cycle,int privilege);
  bool group_open_=false,start_pending_=false,end_pending_=false;
  uint64_t group_cycle_=0,start_pending_cycle_=0,end_pending_cycle_=0;
  uint64_t start_count_=0,end_count_=0,app_retired_=0,restore_cycle_=0,measurement_cycle_=0,end_cycle_=0,retired_=0,overshoot_=0;
  bool restore_started_=false,measuring_=false,pending_=false,start_requested_=false;
  std::string error_;
};
void initialize(bool diff_enabled);
void observe_dut(unsigned hart,uint64_t pc,uint32_t instruction,unsigned size,unsigned fused,uint64_t cycle);
bool enabled();
bool marker_controls_stats();
bool needs_next_pc(uint64_t pc);
void observe(unsigned hart,uint64_t pc,uint64_t next_pc,uint64_t cycle,int privilege=-1);
bool needs_effective_privilege(uint64_t pc);
void fail(const char *why);
bool consume_measurement_start();
std::string status();
void counter_reset_applied(uint64_t cycle);
int finish_cycle();
void finalize_run(int termination_code);
}
#endif
