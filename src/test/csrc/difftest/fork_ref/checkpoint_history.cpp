/* Copyright (c) 2026 BOSC. Licensed under Mulan PSL v2. */
#ifdef CONFIG_DIFFTEST_FORK_REF
#include "checkpoint_history.h"
#include "common.h"
#include "diffstate.h"
#include "difftest.h"
#include "mpool.h"
#include "reftrace/refdrive_trace.h"
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <optional>
#include <semaphore.h>
#include <string>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
constexpr unsigned MAX_TARGETS = 32;
constexpr unsigned MAX_BASES = 1024;

bool setting(const char *name, uint64_t &value, uint64_t upper) {
  const char *s = getenv(name);
  if (!s)
    return true;
  const char *end = s + strlen(s);
  const auto parsed = std::from_chars(s, end, value);
  if (parsed.ec == std::errc{} && parsed.ptr == end && value >= 1 && value <= upper)
    return true;
  fprintf(stderr, "[HISTORY_ERROR] invalid %s\n", name);
  return false;
}

bool parse_count(const char *s, const char *end, uint64_t &value) {
  if (s == end)
    return false;
  uint64_t scale = 1;
  switch (end[-1]) {
    case 'k':
    case 'K':
      scale = 1000ULL;
      --end;
      break;
    case 'm':
    case 'M':
      scale = 1000000ULL;
      --end;
      break;
    case 'b':
    case 'B':
      scale = 1000000000ULL;
      --end;
      break;
    default: break;
  }
  uint64_t n = 0;
  const auto parsed = std::from_chars(s, end, n);
  if (parsed.ec != std::errc{} || parsed.ptr != end || !n || n > UINT64_MAX / scale)
    return false;
  value = n * scale;
  return true;
}

struct Options {
  bool by_cycle = false;
  uint64_t interval = 0, keep = 10, writers = 2;
  std::vector<uint64_t> offsets;

  const char *unit() const {
    return by_cycle ? "cycles" : "instructions";
  }

  uint64_t count(const CheckpointPosition &p) const {
    return by_cycle ? p.cycle : p.instr;
  }

  uint64_t stride() const {
    if (offsets.empty())
      return interval;
    const auto distance = offsets.front();
    return distance / keep + (distance % keep != 0);
  }

  unsigned candidates(uint64_t end) const {
    return offsets.empty() ? std::min(keep, end / interval) : offsets.size();
  }

  // The next grid can start at interval before the first point is reached.
  // A missing offset keeps the boot image until we know the final endpoint.
  uint64_t target(uint64_t end, unsigned i) const {
    if (!offsets.empty())
      return end - std::min(end, offsets[i]);
    return (end / interval - candidates(end) + 1 + i) * interval;
  }

  bool init(const char *spec) {
    by_cycle = false;
    interval = 0;
    keep = 10;
    writers = 2;
    offsets.clear();
    if (!spec || !*spec) {
      fprintf(stderr, "[HISTORY_ERROR] invalid --take-cpt\n");
      return false;
    }
    if (!setting("FPGA_CPT_KEEP", keep, MAX_TARGETS) || !setting("FPGA_CPT_WRITERS", writers, MAX_TARGETS))
      return false;

    if (!strncmp(spec, "cycle:", 6)) {
      by_cycle = true;
      spec += 6;
    } else if (!strncmp(spec, "instr:", 6)) {
      spec += 6;
    }

    const char *end = spec + strlen(spec);
    if (spec == end) {
      fprintf(stderr, "[HISTORY_ERROR] invalid --take-cpt\n");
      return false;
    }
    if (*spec != '-') {
      if (!parse_count(spec, end, interval)) {
        fprintf(stderr, "[HISTORY_ERROR] invalid --take-cpt interval\n");
        return false;
      }
      return true;
    }

    const char *s = spec;
    while (true) {
      if (s == end || *s != '-' || offsets.size() == keep) {
        fprintf(stderr, "[HISTORY_ERROR] --take-cpt offsets must be up to %lu comma-separated -N values\n", keep);
        return false;
      }
      const char *comma = static_cast<const char *>(memchr(s + 1, ',', static_cast<size_t>(end - (s + 1))));
      const char *item_end = comma ? comma : end;
      uint64_t offset = 0;
      if (!parse_count(s + 1, item_end, offset)) {
        fprintf(stderr, "[HISTORY_ERROR] invalid --take-cpt offset\n");
        return false;
      }
      offsets.push_back(offset);
      if (!comma)
        break;
      s = comma + 1;
    }
    // Farthest first puts replay targets in increasing DUT order.
    std::sort(offsets.rbegin(), offsets.rend());
    return true;
  }
} options;

// Boundary 0 is the supervisor's boot image. Each verified segment i
// supplies boundary i + 1, even when its checker is promoted to FAST.
struct Boundary {
  CheckpointPosition pos{};
  std::optional<DifftestStateHash> hash;
  pid_t pid = 0;
  sem_t wake;
  bool replay = false;
};

struct History {
  uint64_t first = 0, last = 0;
  unsigned selected = 0, published = 0;
  uint64_t targets[MAX_TARGETS];
  // In-flight checkers can wait here before earlier segments are trusted.
  Boundary bases[MAX_BASES + MemoryIdxPool::MAX_READERS + 1];

  Boundary &at(uint64_t index) {
    return bases[index % std::size(bases)];
  }
};

History *history = nullptr;
std::string directory, trace_path;
bool private_trace, failed;
constexpr auto PER_FILE = RefDriveTraceEntry::PER_FILE;

bool wait_child(pid_t pid) {
  int status;
  return TEMP_FAILURE_RETRY(waitpid(pid, &status, 0)) == pid && status == 0;
}

// Serialization patches PMEM. Only writer children may modify the
// snapshot, and the parent publishes their images after validating replay.
struct Writers {
  struct Job {
    pid_t pid;
    std::string base;
    uint64_t instr;
  };
  std::vector<Job> jobs;
  size_t reaped = 0;

  void reap() {
    auto &job = jobs[reaped++];
    if (job.pid > 0 && !wait_child(job.pid)) {
      fprintf(stderr, "[CPT_ERROR] instr=%lu pid=%d\n", job.instr, job.pid);
      job.pid = 0;
    }
  }

  void save(RefProxy *proxy, uint64_t target, const CheckpointPosition &p) {
    const auto base = directory + "/history-cycle" + std::to_string(p.cycle) + "-instr" + std::to_string(p.instr) +
                      "-window" + std::to_string(p.window);
    fprintf(stderr, "[HISTORY_TARGET] requested=%lu unit=%s cycle=%lu instr=%lu ref_instr=%lu window=%lu base=%s\n",
            target, options.unit(), p.cycle, p.instr, proxy->ref_get_instr_count(), p.window, base.c_str());
    if (jobs.size() - reaped == options.writers)
      reap();
    fflush(nullptr);
    const pid_t parent = getpid();
    const pid_t pid = fork();
    if (pid == 0) {
      if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent)
        _exit(1);
      for (int sig: {SIGABRT, SIGSEGV, SIGBUS})
        signal(sig, SIG_DFL);
      signal(SIGINT, SIG_IGN);
      signal(SIGTERM, SIG_IGN);
      proxy->ref_trigger_checkpoint((base + ".partial").c_str());
      _exit(0);
    }
    if (pid < 0)
      perror("Checkpoint fork");
    jobs.push_back({pid, base, p.instr});
  }

  bool finish(bool publish, unsigned &published) {
    while (reaped < jobs.size())
      reap();
    for (const auto &job: jobs) {
      const auto partial = job.base + ".partial_memory_.zstd";
      if (publish && job.pid > 0) {
        const auto final = job.base + ".zstd";
        if (!rename(partial.c_str(), final.c_str())) {
          ++published;
          fprintf(stderr, "[CPT_PUBLISH] instr=%lu pid=%d path=%s\n", job.instr, job.pid, final.c_str());
          continue;
        }
        perror("Publish checkpoint");
      }
      unlink(partial.c_str());
    }
    return publish && published == jobs.size();
  }
};

void release(Boundary &base, bool replay = false) {
  if (!base.pid)
    return;
  base.replay = replay;
  sem_post(&base.wake);
  if (!wait_child(base.pid)) {
    fprintf(stderr, "[HISTORY_ERROR] checker pid=%d window=%lu\n", base.pid, base.pos.window);
    failed = true;
  }
  base.pid = 0;
}

// Keep a state strictly before the target to find the first window reaching it.
void trim(uint64_t target) {
  auto &first = history->first;
  const auto old_file = history->at(first).pos.window / PER_FILE;
  for (auto i = first + 1; i <= history->last; ++i) {
    const auto &base = history->at(i);
    if (options.count(base.pos) >= target)
      break;
    if (base.pid) {
      release(history->at(first));
      first = i;
    }
  }
  if (private_trace) {
    const auto keep = history->at(first).pos.window / PER_FILE;
    for (auto i = old_file; i < keep; ++i)
      unlink((trace_path + "/" + std::to_string(i) + DiffTrace<RefDriveTraceEntry>::suffix).c_str());
  }
}

void select_targets() {
  const auto end = options.count(history->at(history->last).pos);
  const auto n = options.candidates(end);
  for (unsigned i = 0; i < n; ++i) {
    const auto target = options.target(end, i);
    if (!target) {
      fprintf(stderr, "[HISTORY_UNAVAILABLE] offset=%lu trusted_end=%lu\n", options.offsets[i], end);
      failed = true;
      continue;
    }
    history->targets[history->selected++] = target;
    if (!options.offsets.empty())
      fprintf(stderr, "[HISTORY_OFFSET] offset=%lu trusted_end=%lu requested=%lu\n", options.offsets[i], end, target);
  }
  if (history->selected)
    trim(history->targets[0]);
}

bool replay(RefProxy *proxy, Writers &output) {
  auto p = history->at(history->first).pos;
  DiffState state(0);
  RefDriveExecutor executor(proxy, &state);
  DiffTrace<RefDriveTraceEntry> trace(trace_path.c_str(), true, PER_FILE, p.window / PER_FILE);
  RefDriveTraceEntry entry;
  for (uint64_t i = 0; i < p.window % PER_FILE; ++i)
    if (!trace.try_read_next(&entry))
      return false;

  unsigned next = 0;
  for (auto i = history->first + 1; i <= history->last && next < history->selected; ++i) {
    const auto &end = history->at(i);
    while (p.window < end.pos.window) {
      if (!trace.try_read_next(&entry))
        return false;
      if (!p.window)
        FirstInstrCommitChecker::init_ref(*proxy, entry.state.regs);
      const auto status = executor.run(entry.state).status;
      if (status != RefDriveExecutor::OK && status != RefDriveExecutor::CRITICAL_MATCH)
        return false;
      p = {p.window + 1, entry.state.trap.cycleCnt, entry.state.trap.instrCnt};
      const auto actual = options.count(p);
      bool selected = false;
      while (next < history->selected && history->targets[next] <= actual) {
        const auto target = history->targets[next++];
        const auto rounding = actual - target;
        fprintf(stderr, "[HISTORY_PRECISION] requested=%lu actual=%lu rounding=%lu unit=%s window=%lu\n", target,
                actual, rounding, options.unit(), p.window);
        if (selected) {
          fprintf(stderr, "[HISTORY_TARGET_ALIAS] requested=%lu window=%lu\n", target, p.window);
          continue;
        }
        selected = true;
        if (!executor.flush())
          return false;
        proxy->sync();
        if (proxy->state.csr.privilegeMode == 3)
          fprintf(stderr, "[HISTORY_SKIP_M] requested=%lu window=%lu\n", target, p.window);
        else
          output.save(proxy, target, p);
      }
      if (next == history->selected && !end.hash)
        return true;
    }
    // A failed SLOW may have executed the failing window. Only a complete
    // segment supplies an independent state and store hash.
    DifftestStateHash actual;
    if (end.hash && (!executor.flush() || !proxy->state_hash(actual) || !(actual == *end.hash))) {
      fprintf(stderr, "[HISTORY_ERROR] replay differs at window=%lu\n", p.window);
      return false;
    }
  }
  return next == history->selected;
}

bool export_images(RefProxy *proxy) {
  Writers output;
  bool valid = false;
  try {
    valid = replay(proxy, output);
  } catch (const std::runtime_error &error) {
    fprintf(stderr, "[HISTORY_ERROR] %s\n", error.what());
  }
  return output.finish(valid, history->published);
}
} // namespace

bool checkpoint_history_enabled() {
  return history != nullptr;
}

bool checkpoint_history_init(const CommonArgs &args, const char *spec) {
  if (!options.init(spec))
    return false;
  directory = create_noop_filename("-history-XXXXXX");
  const auto parent = directory.substr(0, directory.rfind('/'));
  if ((mkdir(parent.c_str(), 0755) && errno != EEXIST) || !mkdtemp(directory.data()))
    return false;

  void *mem = mmap(nullptr, sizeof(History), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED)
    return false;
  history = new (mem) History();
  for (auto &base: history->bases)
    if (sem_init(&base.wake, 1, 0))
      return false;

  private_trace = !args.refdrive_trace_name;
  if (private_trace) {
    trace_path = directory + "/trace";
    auto capture = args;
    capture.refdrive_trace_name = trace_path.c_str();
    difftest_refdrive_trace_configure(capture);
  } else {
    // An explicit --dump-refdrive-trace is configured by parse_args and belongs to the user.
    trace_path = args.refdrive_trace_name;
  }
  fprintf(stderr, "[HISTORY_INIT] spec=%s unit=%s directory=%s\n", spec, options.unit(), directory.c_str());
  return true;
}

bool checkpoint_history_accept(uint64_t seq, CheckpointPosition end, pid_t pid, const DifftestStateHash *hash) {
  auto &base = history->at(seq + 1);
  base.pos = end;
  base.pid = pid;
  base.hash = hash ? std::optional(*hash) : std::nullopt;
  history->last = seq + 1;
  const auto first = options.target(options.count(end), 0);
  trim(first);
  // Keep at most one live accepted base per stride bucket after history->first
  // so retained COW bases stay bounded by <= keep + 2 after trimming.
  if (pid) {
    const auto stride = options.stride();
    const auto bucket = options.count(end) / stride;
    for (auto i = history->last - 1; i > history->first; --i) {
      auto &prev = history->at(i);
      if (!prev.pid)
        continue;
      if (options.count(prev.pos) / stride == bucket)
        release(prev);
      break;
    }
  }
  fprintf(stderr, "[HISTORY_ACCEPT] segment=%lu end_cycle=%lu end_window=%lu pid=%d base_window=%lu\n", seq, end.cycle,
          end.window, pid, history->at(history->first).pos.window);
  if (history->last - history->first >= MAX_BASES) {
    fprintf(stderr, "[HISTORY_PRESSURE] first_target=%lu max_bases=%u\n", first, MAX_BASES);
    failed = true;
  }
  return !failed;
}

[[noreturn]] void checkpoint_history_wait(uint64_t seq, RefProxy *proxy) {
  auto &base = history->at(seq + 1);
  g_packet_pool->cleanup();
  g_packet_pool = nullptr;
  closefrom(3);
  if (TEMP_FAILURE_RETRY(sem_wait(&base.wake)))
    _exit(1);
  if (!base.replay)
    _exit(0);
  const bool ok = export_images(proxy);
  fflush(nullptr);
  _exit(ok ? 0 : 1);
}

bool checkpoint_history_finish(bool export_requested) {
  const bool trace_ok = difftest_refdrive_trace_finish();
  if (export_requested && signal_num) {
    fprintf(stderr, "[HISTORY_CANCELLED] signal=%d export=0\n", signal_num.load());
    export_requested = false;
  }
  const auto end = history->at(history->last).pos.window;
  if (export_requested) {
    if (!trace_ok) {
      fprintf(stderr, "[HISTORY_ERROR] trace write failed\n");
      failed = true;
    } else if (difftest_refdrive_trace_windows() < end) {
      fprintf(stderr, "[HISTORY_ERROR] trace ends before window=%lu\n", end);
      failed = true;
    } else {
      select_targets();
    }
  }
  auto &base = history->at(history->first);
  for (auto i = history->first + 1; i <= history->last; ++i)
    release(history->at(i));
  if (history->selected) {
    fprintf(stderr, "[HISTORY_REPLAY] pid=%d base_window=%lu end_window=%lu selected=%u\n",
            base.pid ? base.pid : getpid(), base.pos.window, end, history->selected);
    fflush(nullptr);
    if (!history->first && (!difftest[0]->set_ref_mode(REF_EXEC_SLOW) || !export_images(difftest[0]->proxy)))
      failed = true;
  }
  release(base, history->selected);
  if (private_trace) {
    const auto last = difftest_refdrive_trace_windows() / PER_FILE;
    for (auto i = base.pos.window / PER_FILE; i <= last; ++i)
      unlink((trace_path + "/" + std::to_string(i) + DiffTrace<RefDriveTraceEntry>::suffix).c_str());
    rmdir(trace_path.c_str());
  }
  if (!history->published)
    rmdir(directory.c_str());
  fprintf(stderr, "[HISTORY_FINISH] export=%d retained_segments=%lu success=%d selected=%u published=%u directory=%s\n",
          export_requested, history->last - history->first, !failed, history->selected, history->published,
          directory.c_str());
  for (auto &b: history->bases)
    sem_destroy(&b.wake);
  munmap(history, sizeof(History));
  history = nullptr;
  return !failed;
}
#endif
