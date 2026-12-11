#include "looppoint.h"
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <algorithm>
#include <memory>
#include <stdexcept>
#include <unistd.h>
#include <cmath>
#include <cstring>
#include <unordered_map>
namespace looppoint {
Tracker::Tracker(const Config &c):config(c),start_count_(c.start.baseline),end_count_(c.end.baseline){
  if(c.version!=2 && c.version!=3){fail("unsupported metrics version");return;}
  if(c.boundary_warning_only && c.version!=3){fail("warning-only boundaries require version 3");return;}
  if(!std::isfinite(c.effective_work_tolerance) || c.effective_work_tolerance<0){fail("invalid effective work tolerance");return;}
  if(c.app_begin>=c.app_end){fail("invalid application range");return;}
  for(const auto &m:{c.start,c.end}){
    if(m.pc<c.app_begin||m.pc>=c.app_end){fail("invalid marker range or baseline");return;}
    if(m.taken&&(m.target<c.app_begin||m.target>=m.pc)){fail("marker target must be an in-app backward edge");return;}
  }
  if(c.start.baseline>c.start.count)boundary_issue("START_ALREADY_PASSED","start already passed at checkpoint");
  if(c.end.baseline>=c.end.count)boundary_issue("END_ALREADY_PASSED","end already reached at checkpoint");
  if(c.effective_diagnostics&&!c.effective_diagnostic_error.empty())warn("EFFECTIVE_MAP_UNAVAILABLE",0);
  if(c.start.pc==c.end.pc && (c.start.baseline!=c.end.baseline || c.start.count>=c.end.count))boundary_issue("INCONSISTENT_SHARED_PC","inconsistent shared-PC markers");
}
void Tracker::fail(const std::string &why){if(error_.empty())error_=why;}
void Tracker::warn(const char *code,uint64_t cycle,uint64_t pc,uint64_t observed,int64_t expected){
  for(const auto &w:warnings_)if(w.code==code)return;
  warnings_.push_back({code,cycle,pc,start_count_,end_count_,observed,expected});
}
void Tracker::boundary_issue(const char *code,const char *message,uint64_t cycle,uint64_t pc){
  if(!config.boundary_warning_only){fail(message);return;}
  warn(code,cycle,pc);
  boundary_invalid_=true;measuring_=false;start_requested_=false;
  start_pending_=false;end_pending_=false;
}
void Tracker::check_work(bool warm,bool completed,uint64_t cycle){
  if(!effective_available()||boundary_invalid_)return;
  uint64_t observed=0,unknown=0;
  for(unsigned h=0;h<2;h++){
    observed+=completed?(warm?start_snapshot_effective[h]:measured_effective(h)):
      (warm?effective_retired[h]:effective_retired[h]-start_snapshot_effective[h]);
    unknown+=completed?(warm?start_snapshot_unknown[h]:end_snapshot_unknown[h]-start_snapshot_unknown[h]):
      (warm?effective_unknown[h]:effective_unknown[h]-start_snapshot_unknown[h]);
  }
  if(unknown){warn(warm?"WARMUP_PRIVILEGE_UNKNOWN":"MEASUREMENT_PRIVILEGE_UNKNOWN",cycle);return;}
  int64_t expected=warm?config.expected_warmup_effective:config.expected_measurement_effective;
  if(expected<0)return;
  long double tolerance=static_cast<long double>(expected)*config.effective_work_tolerance;
  long double delta=static_cast<long double>(observed)-expected;
  if(completed?std::fabs(delta)>tolerance:delta>tolerance)
    warn(warm?(completed?"WARMUP_WORK_OUT_OF_RANGE":"WARMUP_WORK_EXCEEDED"):
      (completed?"MEASUREMENT_WORK_OUT_OF_RANGE":"MEASUREMENT_WORK_EXCEEDED"),cycle,0,observed,expected);
}
void Tracker::finish_run(){
  if(run_finished_)return;
  run_finished_=true;
  if(config.version!=3)return;
  if(!start_seen_){warn("START_NOT_REACHED",last_cycle_,config.start.pc);boundary_invalid_=true;}
  if(!end_seen_){warn("END_NOT_REACHED",last_cycle_,config.end.pc);boundary_invalid_=true;}
}

void Tracker::start_measurement(uint64_t cycle){measuring_=true;measurement_cycle_=cycle;measurement_baseline=hart_retired;start_requested_=true;}
bool Tracker::consume_start(){bool result=start_requested_;start_requested_=false;return result;}
std::string Tracker::diagnostic() const {char b[512];std::snprintf(b,sizeof(b),"restore_started=%d measuring=%d start=%llu/%llu end=%llu/%llu app_retired=%llu last_pc=[0x%llx,0x%llx]",restore_started_,measuring_,(unsigned long long)start_count_,(unsigned long long)config.start.count,(unsigned long long)end_count_,(unsigned long long)config.end.count,(unsigned long long)app_retired_,(unsigned long long)last_pc[0],(unsigned long long)last_pc[1]);return b;}
void Tracker::retire(unsigned hart,uint64_t pc,uint64_t next,uint64_t cycle,int privilege){
  if(config.version==3){retire_v3(hart,pc,next,cycle,privilege);return;}
  if(failed())return;
  if(hart>=2){fail("unexpected hart");return;}
  if(pc<config.app_begin||pc>=config.app_end)return;
  if(!restore_started_){restore_started_=true;restore_cycle_=cycle;if(config.start.baseline==config.start.count)start_measurement(cycle);}
  if(!hart_started[hart]){hart_started[hart]=true;first_cycle[hart]=cycle;first_pc[hart]=pc;}
  ++retired_;++app_retired_;++hart_retired[hart];last_pc[hart]=pc;
  if(pending_){++overshoot_;return;}
  if(pc==config.start.pc)++start_count_;
  if(pc==config.end.pc)++end_count_;
  if(!measuring_ && pc==config.start.pc && start_count_>=config.start.count){
    if(start_count_!=config.start.count || (config.start.taken&&next!=config.start.target)){fail("measurement start occurrence was not the required taken marker");return;}
    start_measurement(cycle);
  }
  if(pc==config.end.pc && end_count_>=config.end.count){
    if(!measuring_){fail("end reached before measurement start");return;}
    if(end_count_!=config.end.count || (config.end.taken&&next!=config.end.target)){fail("measurement end occurrence was not the required taken marker");return;}
    pending_=true;end_cycle_=cycle;
  }
}
void Tracker::retire_v3(unsigned hart,uint64_t pc,uint64_t next,uint64_t cycle,int privilege){
  if(failed() || pending_)return;
  if(hart>=2){fail("unexpected hart");return;}
  if(group_open_ && cycle!=group_cycle_){fail("retirement group crosses cycle without finish_group");return;}
  if(!group_open_){group_open_=true;group_cycle_=cycle;}
  last_cycle_=cycle;
  ++all_retired[hart];
  if(pc<config.app_begin || pc>=config.app_end)return;
  if(effective_available()){
    if(privilege<0)++effective_unknown[hart];
    else if(privilege==0){
      auto upper=std::upper_bound(config.effective_excluded.begin(),config.effective_excluded.end(),pc,
        [](uint64_t value,const std::pair<uint64_t,uint64_t> &range){return value<range.first;});
      bool excluded=upper!=config.effective_excluded.begin() && pc<std::prev(upper)->second;
      if(excluded)++filtered_retired[hart];else ++effective_retired[hart];
    }
  }
  if(!restore_started_){
    restore_started_=true;restore_cycle_=cycle;
    if(config.start.baseline==config.start.count){start_seen_=true;if(!boundary_invalid_){start_pending_=true;start_pending_cycle_=cycle;}}
  }
  if(!hart_started[hart]){hart_started[hart]=true;first_cycle[hart]=cycle;first_pc[hart]=pc;}
  ++retired_;++app_retired_;++hart_retired[hart];last_pc[hart]=pc;
  if(end_pending_){++overshoot_;return;}
  if(pc==config.start.pc)++start_count_;
  if(pc==config.end.pc)++end_count_;
  if(pc==config.start.pc && start_count_==config.start.count)start_seen_=true;
  if(pc==config.end.pc && end_count_==config.end.count)end_seen_=true;
  if(boundary_invalid_)return;
  if(!measuring_ && !start_pending_ && pc==config.start.pc && start_count_>=config.start.count){
    if(start_count_!=config.start.count || (config.start.taken && next!=config.start.target)){
      boundary_issue("START_MARKER_MISMATCH","measurement start occurrence was not the required marker",cycle,pc);return;
    }
    start_pending_=true;start_pending_cycle_=cycle;
  }
  if(pc==config.end.pc && end_count_>=config.end.count){
    if(!measuring_ && !start_pending_){boundary_issue("END_BEFORE_START","end reached before measurement start",cycle,pc);return;}
    if(end_count_!=config.end.count || (config.end.taken && next!=config.end.target)){
      boundary_issue("END_MARKER_MISMATCH","measurement end occurrence was not the required marker",cycle,pc);return;
    }
    end_pending_=true;end_pending_cycle_=cycle;
  }
}
void Tracker::finish_group(){
  if(config.version!=3 || failed() || !group_open_)return;
  if(start_pending_){
    start_measurement(start_pending_cycle_);
    start_snapshot_all=all_retired;start_snapshot_app=hart_retired;
    start_snapshot_effective=effective_retired;start_snapshot_filtered=filtered_retired;start_snapshot_unknown=effective_unknown;
    start_pending_=false;
    check_work(true,true,group_cycle_);
  }
  if(end_pending_){
    end_cycle_=end_pending_cycle_;
    if(end_cycle_<measurement_cycle_){fail("end cycle precedes start cycle");return;}
    end_snapshot_all=all_retired;end_snapshot_app=hart_retired;
    end_snapshot_effective=effective_retired;end_snapshot_filtered=filtered_retired;end_snapshot_unknown=effective_unknown;
    pending_=true;end_pending_=false;
    check_work(false,true,group_cycle_);
  }
  if(!pending_&&!boundary_invalid_)check_work(!measuring_,false,group_cycle_);
  group_open_=false;
}
static std::unique_ptr<Tracker> tracker;
static bool differential_checking=true;
struct LayoutInstruction {unsigned size; uint32_t instruction;};
static std::unordered_map<uint64_t,LayoutInstruction> instruction_layout;
static bool changes_control(uint32_t instruction,unsigned size){
 if(size==4){
   unsigned opcode=instruction&0x7f;
   return opcode==0x63 || opcode==0x67 || opcode==0x6f || opcode==0x6b ||
     (opcode==0x73 && ((instruction>>12)&7)==0);
 }
 unsigned quadrant=instruction&3,funct3=(instruction>>13)&7;
 return (quadrant==1 && (funct3==5 || funct3==6 || funct3==7)) ||
   (quadrant==2 && funct3==4 && ((instruction>>2)&31)==0);
}
static void load_instruction_layout(const std::string &path){
 std::ifstream input(path);
 if(!input)throw std::runtime_error("cannot open no-diff instruction layout");
 std::string pc_text,size_text,instruction_text;
 uint64_t previous=0;
 while(input>>pc_text){
   if(!(input>>size_text>>instruction_text))throw std::runtime_error("incomplete instruction layout");
   size_t used=0;
   uint64_t pc=std::stoull(pc_text,&used,0);
   if(used!=pc_text.size() || pc<=previous)throw std::runtime_error("instruction layout PC order");
   unsigned size=std::stoul(size_text,&used,0);
   if(used!=size_text.size() || (size!=2 && size!=4))throw std::runtime_error("invalid instruction size");
   uint64_t bits=std::stoull(instruction_text,&used,0);
   if(used!=instruction_text.size() || bits>UINT32_MAX || (size==2 && bits>UINT16_MAX) ||
      ((bits&3)==3)!=(size==4))throw std::runtime_error("invalid instruction encoding");
   instruction_layout.emplace(pc,LayoutInstruction{size,static_cast<uint32_t>(bits)});
   previous=pc;
 }
 if(instruction_layout.empty())throw std::runtime_error("empty instruction layout");
}
static bool emitted=false;
static uint64_t reset_cycle=0;
static FILE *warning_events=nullptr;
static size_t warnings_published=0;
static bool diagnostics_finalized=false;
static bool invalid_summary_written=false;
static void publish_warnings();
static void write_diagnostic_summary(bool finished,int termination_code);
std::string status(){return tracker?tracker->diagnostic():"disabled";}
void initialize(bool diff_enabled){
 differential_checking=diff_enabled;instruction_layout.clear();
 const char *path=std::getenv("LP_REGION_CONFIG");if(!path||!*path)return;
 try{
  std::ifstream in(path);if(!in)throw std::runtime_error("cannot open config");
  std::map<std::string,std::string> values;std::string key,value;
  while(in>>key>>value)if(!values.emplace(key,value).second)throw std::runtime_error("duplicate config key");
  auto num=[&](const std::string &k){size_t n=0;auto s=values.at(k);auto v=std::stoull(s,&n,0);if(n!=s.size())throw std::runtime_error("invalid integer");return v;};
  if(num("version")!=2 && num("version")!=3)throw std::runtime_error("W/S/E requires config version2 or version3");
  auto marker=[&](const std::string &p){Marker m;m.pc=num(p+"_pc");m.baseline=num(p+"_baseline");m.count=num(p+"_count");m.target=num(p+"_target");auto kind=values.at(p+"_kind");if(kind!="pc"&&kind!="taken")throw std::runtime_error("invalid marker kind");m.taken=kind=="taken";return m;};
  Config c;
  if(values.count("boundary_warning_only"))c.boundary_warning_only=num("boundary_warning_only")!=0;
  if(values.count("effective_work_tolerance")){size_t used=0;c.effective_work_tolerance=std::stod(values.at("effective_work_tolerance"),&used);if(used!=values.at("effective_work_tolerance").size())throw std::runtime_error("invalid effective work tolerance");}
  c.diagnostic_output=values.count("diagnostic_output")?values.at("diagnostic_output"):values.at("output")+".diagnostics.json";
  c.version=num("version");if(values.count("cpu_frequency_hz"))c.cpu_frequency_hz=num("cpu_frequency_hz");c.region=num("region");c.app_begin=num("app_begin");c.app_end=num("app_end");c.warmup_regions=num("warmup_regions");c.start=marker("start");c.end=marker("end");c.output=values.at("output");if(values.count("effective_diagnostics") && num("effective_diagnostics")){
   c.effective_diagnostics=true;
   if(values.count("expected_warmup_effective"))c.expected_warmup_effective=num("expected_warmup_effective");
   if(values.count("expected_measurement_effective"))c.expected_measurement_effective=num("expected_measurement_effective");
   if(c.version!=3)c.effective_diagnostic_error="effective counting needs metrics v3";
   else if(!values.count("effective_exclude_ranges"))c.effective_diagnostic_error="missing sync exclusion map";
   else {
     std::ifstream ranges(values.at("effective_exclude_ranges"));std::string begin,end;
     if(!ranges)c.effective_diagnostic_error="cannot open sync exclusion map";
     else try {
       while(ranges>>begin){
         if(!(ranges>>end))throw std::runtime_error("incomplete exclusion range");
         size_t a=0,b=0;uint64_t lo=std::stoull(begin,&a,0),hi=std::stoull(end,&b,0);
         if(a!=begin.size()||b!=end.size()||begin[0]=='-'||end[0]=='-'||lo>=hi||(!c.effective_excluded.empty()&&c.effective_excluded.back().second>lo))throw std::runtime_error("invalid exclusion range");
         c.effective_excluded.emplace_back(lo,hi);
       }
     }catch(const std::exception &){c.effective_diagnostic_error="invalid sync exclusion map";}
   }
   if(!c.effective_diagnostic_error.empty())std::fprintf(stderr,"EFFECTIVE_WORK_WARNING: %s; measurement remains enabled\n",c.effective_diagnostic_error.c_str());
 }
 tracker.reset(new Tracker(c));
 warnings_published=0;diagnostics_finalized=false;invalid_summary_written=false;
 if(c.boundary_warning_only||c.effective_diagnostics){
   if(c.diagnostic_output==c.output || c.diagnostic_output==path)throw std::runtime_error("diagnostic output aliases config or receipt");
   if(access(c.diagnostic_output.c_str(),F_OK)==0)throw std::runtime_error("diagnostic summary exists; use a fresh run directory");
   warning_events=std::fopen((c.diagnostic_output+".events.jsonl").c_str(),"wx");
   if(!warning_events)std::fprintf(stderr,"LOOPPOINT_DIAGNOSTIC_IO_WARNING: cannot create warning events; continuing\n");
 }
  if(!diff_enabled){
    if(c.version!=3)tracker->fail("no-diff tracking requires version 3");
    if(c.start.taken||c.end.taken)tracker->fail("no-diff tracking supports plain PC/count markers only");
#ifdef BASIC_DIFFTEST_ONLY
#ifndef FULL_BASIC_DIFF
    tracker->fail("no-diff PC tracking needs FULL_BASIC_DIFF=1; this build omits DUT commit PCs");
#endif
#endif
    if(!values.count("instruction_layout"))tracker->fail("no-diff tracking requires pinned instruction layout");
    else load_instruction_layout(values.at("instruction_layout"));
    std::printf("LOOPPOINT_OBSERVER source=DUT differential_checking=false privilege_diagnostics=unknown\n");
  }
  if(access(c.output.c_str(),F_OK)==0)tracker->fail("receipt already exists; choose fresh run directory");
  std::printf("LOOPPOINT_WSE region=%llu S=0x%llx/%llu baseline=%llu E=0x%llx/%llu baseline=%llu warmup_regions=%llu\n",(unsigned long long)c.region,(unsigned long long)c.start.pc,(unsigned long long)c.start.count,(unsigned long long)c.start.baseline,(unsigned long long)c.end.pc,(unsigned long long)c.end.count,(unsigned long long)c.end.baseline,(unsigned long long)c.warmup_regions);
 }catch(const std::exception &e){std::fprintf(stderr,"LOOPPOINT_CONFIG_ERROR: %s\n",e.what());std::exit(2);}
}
void observe_dut(unsigned hart,uint64_t pc,uint32_t instruction,unsigned size,unsigned fused,uint64_t cycle){
 if(!tracker || tracker->failed())return;
 if(differential_checking){tracker->fail("DUT-only observer invoked with differential checking enabled");return;}
 if(!pc || (pc&1) || (size!=2 && size!=4) || fused>255){tracker->fail("invalid DUT commit metadata");return;}
 const auto &c=tracker->config;
 if(pc<c.app_begin || pc>=c.app_end){
   // ROB compression cannot hide a control transfer before its final instruction.
   // Outside the pinned user ELF, count architectural work but never invent PCs.
   for(unsigned i=0;i<=fused;i++)tracker->retire(hart,pc,0,cycle,-1);
   return;
 }
 std::array<uint64_t,256> pcs;
 uint64_t current=pc;
 for(unsigned i=0;i<=fused;i++){
   auto entry=instruction_layout.find(current);
   if(entry==instruction_layout.end() || current<c.app_begin || current>=c.app_end){
     tracker->fail("DUT application commit missing from instruction layout");return;
   }
   const auto &decoded=entry->second;
   // ROB enqueue retains first-instruction isRVC; only the separate IQ
   // dispatch path substitutes lastIsRVC. RVC opcode bits have already
   // been expanded by the frontend, so compare raw bits only for 32-bit.
   if(i==0 && (decoded.size!=size || (size==4 && decoded.instruction!=instruction))){
     tracker->fail("DUT instruction disagrees with pinned ELF layout");return;
   }
   if(i<fused && changes_control(decoded.instruction,decoded.size)){
     tracker->fail("cannot reconstruct fused commit across a control transfer");return;
   }
   pcs[i]=current;current+=decoded.size;
 }
 // CSRState is not aligned to each pre-instruction privilege in this interface.
 // Keep effective-work diagnostics explicitly unknown instead of guessing U mode.
 for(unsigned i=0;i<=fused;i++)tracker->retire(hart,pcs[i],0,cycle,-1);
}
bool enabled(){return !!tracker;}
bool marker_controls_stats(){return tracker && tracker->config.version==3;}
bool needs_next_pc(uint64_t pc){return tracker&&((tracker->config.start.taken&&pc==tracker->config.start.pc)||(tracker->config.end.taken&&pc==tracker->config.end.pc));}
bool needs_effective_privilege(uint64_t pc){return tracker&&tracker->effective_available()&&pc>=tracker->config.app_begin&&pc<tracker->config.app_end;}
void observe(unsigned h,uint64_t pc,uint64_t next,uint64_t cycle,int privilege){
 static uint64_t trace_count[2]={0,0};
 if(std::getenv("LP_TRACE_COMMITS") && h<2 && trace_count[h]<80){
  std::fprintf(stderr,"LP_COMMIT hart=%u n=%llu cycle=%llu pc=0x%llx next=0x%llx\n",h,(unsigned long long)trace_count[h]++,(unsigned long long)cycle,(unsigned long long)pc,(unsigned long long)next);
 }
 if(tracker)tracker->retire(h,pc,next,cycle,privilege);
}
void fail(const char *why){if(tracker)tracker->fail(why);}
bool consume_measurement_start(){return tracker&&tracker->consume_start();}
static void effective_phase(const Tracker &t,bool warm,std::array<uint64_t,2> &eff,std::array<uint64_t,2> &filtered,std::array<uint64_t,2> &unknown){
 for(unsigned h=0;h<2;h++){
   eff[h]=warm?t.start_snapshot_effective[h]:t.measured_effective(h);
   filtered[h]=warm?t.start_snapshot_filtered[h]:t.measured_filtered(h);
   unknown[h]=warm?t.start_snapshot_unknown[h]:t.end_snapshot_unknown[h]-t.start_snapshot_unknown[h];
 }
}
static void log_effective_phase(const Tracker &t,bool warm){
 if(!t.config.effective_diagnostics)return;
 std::array<uint64_t,2> eff,filtered,unknown;effective_phase(t,warm,eff,filtered,unknown);
 const char *status=!t.effective_available()?"UNAVAILABLE":unknown[0]+unknown[1]?"PARTIAL_UNKNOWN_PRIVILEGE":"AVAILABLE";
 int64_t expected=warm?t.config.expected_warmup_effective:t.config.expected_measurement_effective;
 if(!t.effective_available()){
   std::printf("EFFECTIVE_WORK_%s status=%s action=WARN_ONLY\n",warm?"WARMUP":"MEASUREMENT",status);return;
 }
 std::printf("EFFECTIVE_WORK_%s status=%s hart0=%llu hart1=%llu total=%llu excluded=%llu expected=%lld action=WARN_ONLY\n",warm?"WARMUP":"MEASUREMENT",status,(unsigned long long)eff[0],(unsigned long long)eff[1],(unsigned long long)(eff[0]+eff[1]),(unsigned long long)(filtered[0]+filtered[1]),(long long)expected);
 if(expected>=0 && !unknown[0] && !unknown[1] && std::fabs(static_cast<long double>(eff[0])+eff[1]-expected)>static_cast<long double>(expected)*t.config.effective_work_tolerance)
   std::printf("EFFECTIVE_WORK_WARNING phase=%s count differs from profile; measurement remains enabled\n",warm?"warmup":"measurement");
 std::fflush(stdout);
}
static void write_effective_json(FILE *f,const Tracker &t){
 if(!t.config.effective_diagnostics)return;
 std::fprintf(f,",\n  \"effective_work_diagnostics\": {\"action\":\"WARN_ONLY\",\"population\":\"pre-instruction reference privilege U, application PC range, explicit sync exclusion ranges\",\"interval\":\"warmup through complete S retirement group; measurement (complete S group,complete E group]\",\"reference_interval\":\"QEMU [W,S),[S,E); group-boundary differences may remain\",\"map_available\":%s,",t.effective_available()?"true":"false");
 for(unsigned phase=0;phase<2;phase++){
   bool warm=phase==0;std::array<uint64_t,2> eff,filtered,unknown;effective_phase(t,warm,eff,filtered,unknown);
   int64_t expected=warm?t.config.expected_warmup_effective:t.config.expected_measurement_effective;
   std::fprintf(f,"\"%s\":{\"status\":\"%s\",\"effective_by_hart\":",warm?"warmup":"measurement",!t.effective_available()?"UNAVAILABLE":unknown[0]+unknown[1]?"PARTIAL_UNKNOWN_PRIVILEGE":"AVAILABLE");
   if(t.effective_available())std::fprintf(f,"[%llu,%llu],\"effective_total\":%llu,\"raw_user_app_by_hart\":[%llu,%llu],\"excluded_by_hart\":[%llu,%llu],\"unknown_privilege_by_hart\":[%llu,%llu]",(unsigned long long)eff[0],(unsigned long long)eff[1],(unsigned long long)(eff[0]+eff[1]),(unsigned long long)(eff[0]+filtered[0]),(unsigned long long)(eff[1]+filtered[1]),(unsigned long long)filtered[0],(unsigned long long)filtered[1],(unsigned long long)unknown[0],(unsigned long long)unknown[1]);
   else std::fprintf(f,"null,\"effective_total\":null");
   std::fprintf(f,",\"profile_expected_effective_total\":");
   if(expected>=0)std::fprintf(f,"%lld",(long long)expected);else std::fprintf(f,"null");
   std::fprintf(f,",\"difference_percent\":");
   if(t.effective_available()&&!unknown[0]&&!unknown[1]&&expected>0)std::fprintf(f,"%.9Lf",100.0L*((long double)eff[0]+eff[1]-expected)/expected);else std::fprintf(f,"null");
   std::fprintf(f,"}%s",warm?",":"");
 }
 std::fprintf(f,"}");
}
void counter_reset_applied(uint64_t cycle){reset_cycle=cycle;if(tracker)log_effective_phase(*tracker,true);std::printf("REGION_MEASUREMENT_START region=%llu marker_cycle=%llu perf_reset_request_cycle=%llu\n",(unsigned long long)tracker->config.region,(unsigned long long)tracker->measurement_cycle(),(unsigned long long)cycle);std::fflush(stdout);}

static void publish_warnings(){
 if(!tracker)return;
 const auto &warnings=tracker->warnings();
 while(warnings_published<warnings.size()){
   const auto &w=warnings[warnings_published++];
   std::fprintf(stderr,"LOOPPOINT_WARNING code=%s cycle=%llu S=%llu E=%llu observed=%llu expected=%lld action=CONTINUE\n",w.code.c_str(),(unsigned long long)w.cycle,(unsigned long long)w.start_count,(unsigned long long)w.end_count,(unsigned long long)w.observed,(long long)w.expected);
   if(warning_events){
     std::fprintf(warning_events,"{\"code\":\"%s\",\"cycle\":%llu,\"pc\":\"0x%llx\",\"start_count\":%llu,\"end_count\":%llu,\"observed\":%llu,\"expected\":%lld,\"action\":\"CONTINUE\"}\n",w.code.c_str(),(unsigned long long)w.cycle,(unsigned long long)w.pc,(unsigned long long)w.start_count,(unsigned long long)w.end_count,(unsigned long long)w.observed,(long long)w.expected);
     std::fflush(warning_events);
   }
 }
}
static void write_diagnostic_summary(bool finished,int termination_code){
 if(!tracker || (!tracker->config.boundary_warning_only&&!tracker->config.effective_diagnostics))return;
 const auto &t=*tracker;const auto &c=t.config;
 std::string temp=c.diagnostic_output+".tmp";
 FILE *f=std::fopen(temp.c_str(),"w");
 if(!f){std::fprintf(stderr,"LOOPPOINT_DIAGNOSTIC_IO_WARNING: cannot create summary; continuing\n");return;}
 const char *result=t.failed()?"OBSERVER_ERROR":t.boundary_invalid()?"INVALID_BOUNDARY":!t.success()?"INCOMPLETE":t.warnings().empty()?"ENDPOINTS_PASS":"ENDPOINTS_PASS_WITH_WARNINGS";
 std::fprintf(f,"{\"schema_version\":1,\"region\":%llu,\"validation_status\":\"%s\",\"boundary_warning_only\":%s,\"run_finished\":%s,\"termination_code\":",(unsigned long long)c.region,result,c.boundary_warning_only?"true":"false",finished?"true":"false");
 if(finished)std::fprintf(f,"%d",termination_code);else std::fprintf(f,"null");
 std::fprintf(f,",\"measurement_valid\":%s,\"start_seen\":%s,\"end_seen\":%s,\"final_observed_start_count\":%llu,\"final_observed_end_count\":%llu,\"measured_cycles\":",t.success()?"true":"false",t.start_seen()?"true":"false",t.end_seen()?"true":"false",(unsigned long long)t.count_start(),(unsigned long long)t.count_end());
 if(t.success())std::fprintf(f,"%llu",(unsigned long long)t.measurement_elapsed());else std::fprintf(f,"null");
 std::fprintf(f,",\"observed_all_by_hart\":[%llu,%llu],\"effective_available\":%s,\"observed_effective_by_hart\":",(unsigned long long)t.all_retired[0],(unsigned long long)t.all_retired[1],t.effective_available()?"true":"false");
 if(t.effective_available())std::fprintf(f,"[%llu,%llu]",(unsigned long long)t.effective_retired[0],(unsigned long long)t.effective_retired[1]);else std::fprintf(f,"null");
 std::fprintf(f,",\"observed_unknown_privilege_by_hart\":[%llu,%llu],\"effective_work_tolerance\":%.9g,\"warning_count\":%zu,\"warnings\":[",(unsigned long long)t.effective_unknown[0],(unsigned long long)t.effective_unknown[1],c.effective_work_tolerance,t.warnings().size());
 bool first=true;for(const auto &w:t.warnings()){
   std::fprintf(f,"%s{\"code\":\"%s\",\"cycle\":%llu,\"start_count\":%llu,\"end_count\":%llu,\"observed\":%llu,\"expected\":%lld}",first?"":",",w.code.c_str(),(unsigned long long)w.cycle,(unsigned long long)w.start_count,(unsigned long long)w.end_count,(unsigned long long)w.observed,(long long)w.expected);first=false;
 }
 std::fprintf(f,"],\"performance_accuracy_validated\":false}\n");
 bool bad=std::ferror(f);int close=std::fclose(f);
 if(bad||close||std::rename(temp.c_str(),c.diagnostic_output.c_str()))std::fprintf(stderr,"LOOPPOINT_DIAGNOSTIC_IO_WARNING: cannot publish summary; continuing\n");
}
void finalize_run(int termination_code){
 if(!tracker||diagnostics_finalized)return;
 tracker->finish_run();publish_warnings();write_diagnostic_summary(true,termination_code);
 if(warning_events){std::fclose(warning_events);warning_events=nullptr;}
 diagnostics_finalized=true;
}

int finish_cycle(){
 if(!tracker)return 0;
 tracker->finish_group();
 publish_warnings();
 if(tracker->failed()){write_diagnostic_summary(false,0);std::fprintf(stderr,"LOOPPOINT_ERROR: %s %s\n",tracker->error().c_str(),tracker->diagnostic().c_str());return -1;}
 if(tracker->boundary_invalid()){if(!invalid_summary_written){write_diagnostic_summary(false,0);invalid_summary_written=true;}return 0;}
 if(!tracker->pending())return 0;
 if(emitted)return 1;
 const auto&t=*tracker;const auto&c=t.config;std::string temp=c.output+".tmp";FILE*f=std::fopen(temp.c_str(),"wx");if(!f){tracker->fail("cannot create receipt");return -1;}
 std::fprintf(f,"{\n  \"status\": \"REGION_END_REACHED\",\n  \"region\": %llu,\n  \"warmup_regions\": %llu,\n  \"counter_scope\": \"global across both harts\",\n  \"restore_first_application_cycle\": %llu,\n  \"measurement_start_cycle\": %llu,\n  \"end_cycle\": %llu,\n  \"warmup_cycles\": %llu,\n  \"measured_cycles\": %llu,\n  \"perf_reset_request_cycle\": %llu,\n  \"start_pc\": \"0x%llx\",\n  \"start_count\": %llu,\n  \"end_pc\": \"0x%llx\",\n  \"end_count\": %llu,\n  \"application_retired_including_warmup\": %llu,\n  \"same_group_post_endpoint_instructions\": %llu,\n  \"differential_checking\": %s,\n  \"final_group_difftest_passed\": %s,\n  \"performance_accuracy_validated\": false,\n  \"boundary_precision\": \"retirement cycle; all cores complete group observed; perf reset requested next cycle\",\n  \"harts\": [\n",
 (unsigned long long)c.region,(unsigned long long)c.warmup_regions,(unsigned long long)t.restore_cycle(),(unsigned long long)t.measurement_cycle(),(unsigned long long)t.end_cycle(),(unsigned long long)t.warmup_elapsed(),(unsigned long long)t.measurement_elapsed(),(unsigned long long)reset_cycle,(unsigned long long)c.start.pc,(unsigned long long)c.start.count,(unsigned long long)c.end.pc,(unsigned long long)t.count_end(),(unsigned long long)t.retired(),(unsigned long long)t.overshoot(),differential_checking?"true":"false",differential_checking?"true":"false");
 for(unsigned h=0;h<2;h++)std::fprintf(f,"    {\"hart\": %u, \"started\": %s, \"first_pc\": \"0x%llx\", \"first_cycle\": %llu, \"application_retired_including_warmup\": %llu, \"application_retired_since_S_including_final_group\": %llu}%s\n",h,t.hart_started[h]?"true":"false",(unsigned long long)t.first_pc[h],(unsigned long long)t.first_cycle[h],(unsigned long long)t.hart_retired[h],(unsigned long long)(t.hart_retired[h]-t.measurement_baseline[h]),h==0?",":"");
 std::fprintf(f,"  ]");
 if(c.version==3){
   uint64_t all=0,app=0;
   for(unsigned h=0;h<2;h++){all+=t.measured_all(h);app+=t.measured_app(h);}
   std::fprintf(f,",\n  \"schema_version\": 3,\n  \"instruction_interval\": \"(start-cycle complete retirement group, end-cycle complete retirement group] across both harts\",\n  \"instruction_source\": \"%s\",\n  \"application_population\": \"PC address range only; includes synchronization; not filtered BBV effective work\",\n  \"measured_retired_instructions_all\": %llu,\n  \"measured_retired_instructions_application_range\": %llu,\n  \"hardware_perf_counters_exact_to_marker\": false,\n  \"perf_reset_request_is_not_hardware_ack\": true,\n  \"measurement_harts\": [\n",differential_checking?"reference-expanded architectural commits, including kernel/runtime/skipped non-fused commits":"DUT architectural commits; fused application PCs expanded from pinned instruction layout",(unsigned long long)all,(unsigned long long)app);
   for(unsigned h=0;h<2;h++){
     std::fprintf(f,"    {\"hart\": %u, \"start_all_snapshot\": %llu, \"end_all_snapshot\": %llu, \"measured_retired_all\": %llu, \"warmup_retired_all_including_restore\": %llu, \"start_application_snapshot\": %llu, \"end_application_snapshot\": %llu, \"measured_retired_application_range\": %llu}%s\n",h,(unsigned long long)t.start_snapshot_all[h],(unsigned long long)t.end_snapshot_all[h],(unsigned long long)t.measured_all(h),(unsigned long long)t.start_snapshot_all[h],(unsigned long long)t.start_snapshot_app[h],(unsigned long long)t.end_snapshot_app[h],(unsigned long long)t.measured_app(h),h==0?",":"");
   }
   std::fprintf(f,"  ],\n  \"cpu_frequency_hz\": %llu,\n  \"simulated_elapsed_ns\": ",(unsigned long long)c.cpu_frequency_hz);
   if(c.cpu_frequency_hz)std::fprintf(f,"%.9Lf",(long double)t.measurement_elapsed()*1000000000.0L/c.cpu_frequency_hz);
   else std::fprintf(f,"null");
 }
 write_effective_json(f,t);
 std::fprintf(f,"\n}\n");bool bad=std::ferror(f);int close=std::fclose(f);if(bad||close||std::rename(temp.c_str(),c.output.c_str())){tracker->fail("cannot publish receipt");return -1;}
 log_effective_phase(t,false);
 write_diagnostic_summary(false,0);
 emitted=true;std::printf("REGION_END_REACHED region=%llu cycle=%llu warmup_cycles=%llu measured_cycles=%llu\n",(unsigned long long)c.region,(unsigned long long)t.end_cycle(),(unsigned long long)t.warmup_elapsed(),(unsigned long long)t.measurement_elapsed());std::fflush(stdout);return 1;
}
}
