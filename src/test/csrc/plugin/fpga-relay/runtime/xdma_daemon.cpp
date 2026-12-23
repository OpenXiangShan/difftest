/***************************************************************************************
* Copyright (c) 2025-2026 Beijing Institute of Open Source Chip (BOSC)
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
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
#include "daemon.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <sys/mman.h>
#include <thread>
using namespace fpga_relay;

static volatile sig_atomic_t interrupted = 0;
static void interrupt(int) {
  interrupted = 1;
  cancelled = 1;
}
static void wake(int) {}
static std::atomic<bool> stopping{false};

struct RelayConfig {
  CommonOptions common;
  size_t batch_read = 64;
  const char *prefix = "/dev/xdma0";
};

static bool unblock_sigusr1() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGUSR1);
  return pthread_sigmask(SIG_UNBLOCK, &set, nullptr) == 0;
}

static void stream_c2h(int sock, int device, const PacketLayout &layout, const RelayConfig &cfg) {
  tune_socket(sock, false);
  const size_t packet = layout.packet_bytes();
  const size_t batch_pkts = std::max<size_t>(1, std::min<size_t>(cfg.batch_read, MAX_BLOCK / packet));
  const size_t read_bytes = batch_pkts * packet;
  const size_t max_slab_pkts = std::max<size_t>(1, MAX_BLOCK / packet);
  const size_t slab_pkts = std::max<size_t>(1, std::min<size_t>(cfg.common.slab_pkts, max_slab_pkts));
  const size_t slab_bytes = slab_pkts * packet;

  struct RawItem {
    std::vector<uint8_t> data;
    size_t accounted_bytes = 0;
    uint32_t error = 0;
    bool eof = false;
  };

  constexpr size_t MAX_RAW_Q_BYTES = 32 * 1024 * 1024;
  constexpr size_t MAX_RAW_Q_ITEMS = 512;

  std::mutex raw_mu;
  std::condition_variable raw_cv;
  std::deque<RawItem> raw_q;
  WireQueue wire_q;
  std::vector<uint8_t> raw_stage, raw_spare;
  raw_stage.reserve(slab_bytes + read_bytes);
  raw_spare.reserve(slab_bytes + read_bytes);
  auto raw_stage_since = std::chrono::steady_clock::now();
  size_t raw_q_bytes = 0;
  bool raw_stop = false;
  std::atomic<bool> stop{false}, reader_done{false};

  auto request_stop = [&]() {
    stop.store(true, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lk(raw_mu);
      raw_stop = true;
    }
    raw_cv.notify_all();
    wire_q.request_stop();
  };

  EncoderStats stats;
  std::atomic<uint64_t> total_reads{0}, total_pkts_read{0};

  // Stage 1: C2H device reader
  std::thread reader([&]() {
    if (!unblock_sigusr1()) {
      std::lock_guard<std::mutex> lk(raw_mu);
      raw_q.push_back(RawItem{{}, 0, static_cast<uint32_t>(errno ? errno : EIO), true});
      raw_cv.notify_all();
      reader_done.store(true, std::memory_order_release);
      return;
    }
    void *buf = nullptr;
    if (int st = posix_memalign(&buf, 4096, read_bytes); st != 0) {
      std::lock_guard<std::mutex> lk(raw_mu);
      raw_q.push_back(RawItem{{}, 0, static_cast<uint32_t>(st), true});
      raw_cv.notify_all();
      reader_done.store(true, std::memory_order_release);
      return;
    }
    auto flush_stage_locked = [&](std::unique_lock<std::mutex> &lk) {
      if (raw_stage.empty())
        return false;
      const size_t cap = raw_stage.capacity();
      raw_cv.wait(lk, [&]() {
        return raw_stop || raw_stage.empty() ||
               (raw_q.size() < MAX_RAW_Q_ITEMS && (raw_q.empty() || raw_q_bytes + cap <= MAX_RAW_Q_BYTES));
      });
      if (raw_stop || raw_stage.empty())
        return false;
      RawItem item;
      item.data = std::move(raw_stage);
      item.accounted_bytes = item.data.capacity();
      raw_q_bytes += item.accounted_bytes;
      raw_q.push_back(std::move(item));
      if (!raw_spare.empty() || raw_spare.capacity() >= slab_bytes + read_bytes) {
        raw_stage = std::move(raw_spare);
        raw_stage.clear();
      } else {
        raw_stage.clear();
        raw_stage.reserve(slab_bytes + read_bytes);
      }
      return true;
    };

    auto push_chunk = [&](const uint8_t *src, size_t len) {
      std::unique_lock<std::mutex> lk(raw_mu);
      if (raw_stop)
        return;
      const size_t prev_sz = raw_stage.size();
      if (prev_sz == 0)
        raw_stage_since = std::chrono::steady_clock::now();
      raw_stage.insert(raw_stage.end(), src, src + len);
      bool notify = (prev_sz < packet);
      if (raw_stage.size() >= slab_bytes) {
        if (flush_stage_locked(lk))
          notify = true;
      }
      lk.unlock();
      if (notify)
        raw_cv.notify_all();
    };

    auto push_event = [&](uint32_t err, bool is_eof) {
      std::unique_lock<std::mutex> lk(raw_mu);
      if (!raw_stage.empty())
        flush_stage_locked(lk);
      if (err == ETIMEDOUT && !is_eof && !raw_q.empty() && raw_q.back().data.empty() &&
          raw_q.back().error == ETIMEDOUT && !raw_q.back().eof) {
        return; // coalesce adjacent idle timeouts
      }
      raw_cv.wait(lk, [&]() { return raw_stop || raw_q.size() < MAX_RAW_Q_ITEMS; });
      if (!raw_stop)
        raw_q.push_back(RawItem{{}, 0, err, is_eof});
      lk.unlock();
      raw_cv.notify_all();
    };

    bool first_read = true;
    while (!stop.load(std::memory_order_acquire) && !stopping && !interrupted) {
      // The very first C2H read sets the XDMA driver's per-packet FIFO length.
      size_t req_bytes = first_read ? packet : read_bytes;
      ssize_t n = read(device, buf, req_bytes);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0) {
        uint32_t err = n < 0 ? static_cast<uint32_t>(errno) : 0;
        bool is_eof = (n == 0 || err != ETIMEDOUT);
        push_event(err, is_eof);
        if (is_eof)
          break;
        continue;
      }
      first_read = false;
      total_reads.fetch_add(1, std::memory_order_relaxed);
      total_pkts_read.fetch_add(static_cast<uint64_t>(n) / packet, std::memory_order_relaxed);
      push_chunk(static_cast<const uint8_t *>(buf), static_cast<size_t>(n));
    }
    free(buf);
    reader_done.store(true, std::memory_order_release);
  });

  // Stage 2: Zero-schema MASK-COL + ZSTD compressor (flushes idle partial slabs after 15ms)
  std::thread compressor([&]() {
    SlabAccumulator accum(packet, slab_bytes, slab_bytes + read_bytes, layout, cfg.common.level, wire_q, stats);

    while (true) {
      RawItem item;
      bool got_item = false;
      bool timed_flush = false;
      {
        std::unique_lock<std::mutex> lk(raw_mu);
        auto wake_pred = [&]() { return raw_stop || !raw_q.empty() || raw_stage.size() >= slab_bytes; };
        if (accum.size() + raw_stage.size() < packet) {
          raw_cv.wait(lk, [&]() { return wake_pred() || accum.size() + raw_stage.size() >= packet; });
        } else {
          auto base_t = accum.empty() ? raw_stage_since : accum.start_time();
          if (!accum.empty() && !raw_stage.empty() && raw_stage_since < base_t)
            base_t = raw_stage_since;
          raw_cv.wait_until(lk, base_t + IDLE_FLUSH_INTERVAL, wake_pred);
        }
        if (!raw_q.empty()) {
          item = std::move(raw_q.front());
          raw_q.pop_front();
          raw_q_bytes -= item.accounted_bytes;
          got_item = true;
        } else if (!raw_stage.empty() &&
                   (raw_stage.size() >= slab_bytes || raw_stop ||
                    (accum.size() + raw_stage.size() >= packet &&
                     std::chrono::steady_clock::now() - raw_stage_since >= IDLE_FLUSH_INTERVAL))) {
          item.data = std::move(raw_stage);
          raw_stage.clear();
          if (raw_spare.capacity() >= slab_bytes + read_bytes) {
            raw_stage = std::move(raw_spare);
            raw_stage.clear();
          } else {
            raw_stage.reserve(slab_bytes + read_bytes);
          }
          got_item = true;
          timed_flush = (item.data.size() < slab_bytes);
        } else if (raw_stop) {
          break;
        }
      }
      if (got_item) {
        raw_cv.notify_all();
        if (!item.data.empty()) {
          accum.append(item.data.data(), item.data.size());
          if (item.data.capacity() >= slab_bytes + read_bytes) {
            std::lock_guard<std::mutex> lk(raw_mu);
            if (raw_spare.capacity() < slab_bytes + read_bytes) {
              item.data.clear();
              raw_spare = std::move(item.data);
            }
          }
          if (accum.size() >= slab_bytes)
            accum.flush(false);
          else if (timed_flush)
            accum.flush(true);
        }
        if (item.error || item.eof) {
          accum.flush(true);
          uint32_t eof_err = item.error;
          if (item.eof && !accum.empty()) {
            // A terminal EOF cannot complete a truncated trailing packet.
            accum.clear();
            if (eof_err == 0)
              eof_err = EPROTO;
          }
          wire_q.push(FRAME_EOF, eof_err, {});
          if (item.eof)
            break;
        }
      } else if (accum.size() >= packet &&
                 std::chrono::steady_clock::now() - accum.start_time() >= IDLE_FLUSH_INTERVAL) {
        accum.flush(true);
      }
    }
    accum.flush(true);
  });

  // Stage 3: TCP sender
  run_wire_sender(sock, wire_q, interrupted, stopping);

  request_stop();
  while (!reader_done.load(std::memory_order_acquire)) {
    pthread_kill(reader.native_handle(), SIGUSR1);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  reader.join();
  compressor.join();
  shutdown(sock, SHUT_WR);

  double u_s = 0.0, s_s = 0.0;
  get_process_cpu_times(u_s, s_s);
  double raw_mb = stats.total_raw_bytes.load() / (1024.0 * 1024.0);
  double wire_mb = stats.total_wire_bytes.load() / (1024.0 * 1024.0);
  double ratio = wire_mb > 0 ? raw_mb / wire_mb : 0.0;
  double avg_pkts = total_reads.load() ? static_cast<double>(total_pkts_read.load()) / total_reads.load() : 0.0;
  fprintf(stderr,
          "[xdma-relay] level=%d batch=%zu slab=%zu | raw=%.2fMB wire=%.2fMB ratio=%.2fx | "
          "reads=%llu avg_pkts=%.1f | cpu_user=%.2fs cpu_sys=%.2fs | frames mask=%llu raw=%llu\n",
          cfg.common.level, batch_pkts, slab_pkts, raw_mb, wire_mb, ratio,
          static_cast<unsigned long long>(total_reads.load()), avg_pkts, u_s, s_s,
          static_cast<unsigned long long>(stats.frames_mask.load()),
          static_cast<unsigned long long>(stats.frames_raw.load()));
}

static void stream(int sock, int device, PacketLayout layout, RelayConfig cfg) {
  if (!wait_stream_start(sock, interrupted, stopping))
    return;
  stream_c2h(sock, device, layout, cfg);
}

int main(int argc, char **argv) {
  RelayConfig cfg;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--help") {
      puts(
          "fpga-xdma-relay --connect IPv4 --port N --token-file PATH "
          "[--level N] [--batch-read N] [--slab-pkts N] [--connect-timeout SECONDS] [--device-prefix PATH]");
      return 0;
    }
    if (++i == argc) {
      fprintf(stderr, "missing relay option value\n");
      return 2;
    }
    const ArgStatus st = parse_common_value(arg, argv[i], cfg.common);
    if (st == ArgStatus::Handled)
      continue;
    if (st == ArgStatus::Error)
      return 2;
    if (arg == "--device-prefix") {
      cfg.prefix = argv[i];
    } else if (arg == "--batch-read") {
      unsigned long value = 0;
      if (!parse_ulong(argv[i], value, 1, std::numeric_limits<unsigned long>::max()))
        return 2;
      cfg.batch_read = value;
    } else {
      fprintf(stderr, "unknown relay option: %s\n", arg.c_str());
      return 2;
    }
  }
  struct sigaction sa {};
  sa.sa_handler = interrupt;
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  sa.sa_handler = wake;
  sigaction(SIGUSR1, &sa, nullptr);
  int control = -1, user = -1, h2c = -1;
  std::vector<int> sockets, devices;
  std::vector<std::thread> workers;
  int result = 0;
  try {
    std::string token = token_file(cfg.common.token_path);
    sockaddr_in address = endpoint(cfg.common.ip, cfg.common.port);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(cfg.common.timeout);
    control = connect_peer(address, deadline, interrupted);
    tune_socket(control, true);
    require(authenticate(control, token, false), "relay authenticate control");
    uint32_t channels = 0;
    PacketLayout layout{};
    require(read_control_profile(control, channels, layout) && channels && channels <= 16, "relay profile");
    std::string device_prefix = cfg.prefix;
    user = open((device_prefix + "_user").c_str(), O_RDWR | O_SYNC | O_CLOEXEC);
    require(put(control, user < 0 ? errno : 0) && user >= 0, "relay open user");
    for (unsigned i = 0; i < channels; ++i) {
      int sock = connect_peer(address, deadline, interrupted);
      sockets.push_back(sock);
      require(authenticate(sock, token, false), "relay authenticate stream");
      int device = open((device_prefix + "_c2h_" + std::to_string(i)).c_str(), O_RDONLY | O_CLOEXEC);
      devices.push_back(device);
      require(put(sock, i) && put(sock, device < 0 ? errno : 0) && device >= 0, "relay open C2H");
    }
    socket_timeout(control);
    for (int fd: sockets)
      socket_timeout(fd);
    for (unsigned i = 0; i < channels; ++i)
      workers.emplace_back(stream, sockets[i], devices[i], layout, cfg);
    auto mmio_access = [&](uint32_t addr, uint32_t &value, bool is_write) -> uint32_t {
      off_t base = addr & ~uint32_t(4095);
      void *mapped = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, user, base);
      if (mapped == MAP_FAILED)
        return static_cast<uint32_t>(errno);
      volatile uint32_t *reg = reinterpret_cast<volatile uint32_t *>(static_cast<char *>(mapped) + (addr & 4095));
      if (is_write)
        *reg = value;
      else
        value = *reg;
      munmap(mapped, 4096);
      return 0;
    };
    serve_control_rpc(
        control, interrupted, [&](uint32_t addr, uint32_t &value) { return mmio_access(addr, value, false); },
        [&](uint32_t addr, uint32_t value) { return mmio_access(addr, value, true); },
        [&](const void *buffer, size_t size, size_t &written) -> uint32_t {
          if (h2c < 0)
            h2c = open((device_prefix + "_h2c_0").c_str(), O_WRONLY | O_CLOEXEC);
          uint32_t status = h2c < 0 ? static_cast<uint32_t>(errno) : 0;
          while (!status && written < size && !interrupted) {
            ssize_t n = write(h2c, static_cast<const char *>(buffer) + written, size - written);
            if (n < 0 && errno == EINTR)
              continue;
            if (n <= 0) {
              status = n < 0 ? static_cast<uint32_t>(errno) : static_cast<uint32_t>(EIO);
              break;
            }
            written += static_cast<size_t>(n);
          }
          return status;
        },
        [&]() -> uint32_t {
          stopping = true;
          for (int sock: sockets)
            shutdown(sock, SHUT_RDWR);
          for (auto &worker: workers)
            if (worker.joinable())
              worker.join();
          return 0;
        });
  } catch (const std::exception &e) {
    fprintf(stderr, "XDMA relay: %s\n", e.what());
    result = 1;
  }
  stopping = true;
  if (control >= 0) {
    shutdown(control, SHUT_RDWR);
    close(control);
  }
  for (int sock: sockets)
    shutdown(sock, SHUT_RDWR);
  for (auto &worker: workers)
    if (worker.joinable())
      worker.join();
  for (int sock: sockets)
    close(sock);
  for (int device: devices)
    if (device >= 0)
      close(device);
  if (user >= 0)
    close(user);
  if (h2c >= 0)
    close(h2c);
  return result;
}
