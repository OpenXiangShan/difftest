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
#ifndef __FPGA_RELAY_DAEMON_H__
#define __FPGA_RELAY_DAEMON_H__
#include "wire.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <sys/resource.h>
#include <thread>
#include <vector>

namespace fpga_relay {

constexpr size_t MAX_WIRE_Q_BYTES = 16 * 1024 * 1024;
constexpr size_t MAX_WIRE_Q_ITEMS = 64;
constexpr auto IDLE_FLUSH_INTERVAL = std::chrono::milliseconds(15);

struct CommonOptions {
  const char *ip = nullptr;
  const char *token_path = nullptr;
  unsigned port = 0;
  unsigned timeout = 120;
  int level = 5;
  size_t slab_pkts = 4096;
};

enum class ArgStatus {
  Handled,
  Unhandled,
  Error
};

inline bool parse_ulong(const char *s, unsigned long &out, unsigned long min_val, unsigned long max_val) {
  if (!s || *s < '0' || *s > '9')
    return false;
  char *end = nullptr;
  errno = 0;
  unsigned long val = strtoul(s, &end, 10);
  if (!end || *end || errno == ERANGE || val < min_val || val > max_val)
    return false;
  out = val;
  return true;
}

inline ArgStatus parse_common_value(const std::string &arg, const char *val, CommonOptions &opts) {
  if (arg == "--connect") {
    opts.ip = val;
    return ArgStatus::Handled;
  }
  if (arg == "--token-file") {
    opts.token_path = val;
    return ArgStatus::Handled;
  }
  unsigned long num = 0;
  if (arg == "--port") {
    if (!parse_ulong(val, num, 1, 65535))
      return ArgStatus::Error;
    opts.port = static_cast<unsigned>(num);
    return ArgStatus::Handled;
  }
  if (arg == "--connect-timeout") {
    if (!parse_ulong(val, num, 1, 65535))
      return ArgStatus::Error;
    opts.timeout = static_cast<unsigned>(num);
    return ArgStatus::Handled;
  }
  if (arg == "--level") {
    if (!parse_ulong(val, num, 1, 19))
      return ArgStatus::Error;
    opts.level = static_cast<int>(num);
    return ArgStatus::Handled;
  }
  if (arg == "--slab-pkts") {
    if (!parse_ulong(val, num, 1, std::numeric_limits<unsigned long>::max()))
      return ArgStatus::Error;
    opts.slab_pkts = static_cast<size_t>(num);
    return ArgStatus::Handled;
  }
  return ArgStatus::Unhandled;
}

struct WireItem {
  uint32_t ftype = FRAME_EOF;
  uint32_t aux = 0;
  std::vector<uint8_t> payload;
  size_t accounted_bytes = 0;
};

struct EncoderStats {
  std::atomic<uint64_t> total_raw_bytes{0};
  std::atomic<uint64_t> total_wire_bytes{0};
  std::atomic<uint64_t> frames_mask{0};
  std::atomic<uint64_t> frames_raw{0};
};

class WireQueue {
public:
  enum class PopStatus {
    Item,
    Idle,
    Stopped
  };

  void push(uint32_t ftype, uint32_t aux, std::vector<uint8_t> &&payload) {
    WireItem w;
    w.ftype = ftype;
    w.aux = aux;
    w.payload = std::move(payload);
    w.accounted_bytes = w.payload.capacity();
    {
      std::unique_lock<std::mutex> lk(mu_);
      cv_.wait(lk, [&]() {
        return stop_ ||
               (q_.size() < MAX_WIRE_Q_ITEMS && (q_.empty() || bytes_ + w.accounted_bytes <= MAX_WIRE_Q_BYTES));
      });
      if (!stop_) {
        bytes_ += w.accounted_bytes;
        q_.push_back(std::move(w));
      }
    }
    cv_.notify_all();
  }

  PopStatus pop_wait(std::chrono::milliseconds timeout, WireItem &out) {
    {
      std::unique_lock<std::mutex> lk(mu_);
      if (!cv_.wait_for(lk, timeout, [&]() { return stop_ || !q_.empty(); }))
        return PopStatus::Idle;
      if (stop_ && q_.empty())
        return PopStatus::Stopped;
      out = std::move(q_.front());
      q_.pop_front();
      bytes_ -= out.accounted_bytes;
    }
    cv_.notify_all();
    return PopStatus::Item;
  }

  void request_stop() {
    {
      std::lock_guard<std::mutex> lk(mu_);
      stop_ = true;
    }
    cv_.notify_all();
  }

private:
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<WireItem> q_;
  size_t bytes_ = 0;
  bool stop_ = false;
};

class SlabEncoder {
public:
  explicit SlabEncoder(int level) {
    cctx_ = ZSTD_createCCtx();
    if (cctx_) {
      ZSTD_CCtx_setParameter(cctx_, ZSTD_c_compressionLevel, level);
      ZSTD_CCtx_setParameter(cctx_, ZSTD_c_checksumFlag, 0);
    }
  }

  ~SlabEncoder() {
    if (cctx_)
      ZSTD_freeCCtx(cctx_);
  }

  SlabEncoder(const SlabEncoder &) = delete;
  SlabEncoder &operator=(const SlabEncoder &) = delete;

  void emit(const uint8_t *ptr, size_t chunk_sz, const PacketLayout &layout, WireQueue &wq, EncoderStats &stats) {
    stats.total_raw_bytes.fetch_add(chunk_sz, std::memory_order_relaxed);
    const size_t packet = layout.packet_bytes();
    if (cctx_ && layout.supports_mask32() && packet > 0 && (chunk_sz % packet) == 0) {
      std::vector<uint8_t> out;
      uint8_t first_idx = 0;
      if (encode_mask32_slab(ptr, static_cast<uint32_t>(chunk_sz / packet), layout, cctx_, out, first_idx)) {
        stats.frames_mask.fetch_add(1, std::memory_order_relaxed);
        stats.total_wire_bytes.fetch_add(12 + out.size(), std::memory_order_relaxed);
        wq.push(FRAME_MASK32, first_idx, std::move(out));
        return;
      }
    }
    if (cctx_) {
      std::vector<uint8_t> out;
      if (zstd_oneshot_compress(cctx_, ptr, chunk_sz, out) && out.size() < chunk_sz) {
        stats.frames_raw.fetch_add(1, std::memory_order_relaxed);
        stats.total_wire_bytes.fetch_add(12 + out.size(), std::memory_order_relaxed);
        wq.push(FRAME_RAW, static_cast<uint32_t>(chunk_sz), std::move(out));
        return;
      }
    }
    std::vector<uint8_t> out(ptr, ptr + chunk_sz);
    stats.frames_raw.fetch_add(1, std::memory_order_relaxed);
    stats.total_wire_bytes.fetch_add(12 + out.size(), std::memory_order_relaxed);
    wq.push(FRAME_RAW, 0, std::move(out));
  }

private:
  ZSTD_CCtx *cctx_ = nullptr;
};

class SlabAccumulator {
public:
  SlabAccumulator(size_t packet_bytes, size_t slab_bytes, size_t reserve_bytes, const PacketLayout &layout, int level,
                  WireQueue &wire_q, EncoderStats &stats)
      : packet_(packet_bytes), slab_bytes_(slab_bytes), layout_(layout), encoder_(level), wire_q_(wire_q),
        stats_(stats) {
    accum_.reserve(reserve_bytes);
  }

  void append(const uint8_t *data, size_t len) {
    if (len == 0)
      return;
    if (accum_.empty())
      start_ = std::chrono::steady_clock::now();
    accum_.insert(accum_.end(), data, data + len);
  }

  bool empty() const {
    return accum_.empty();
  }

  size_t size() const {
    return accum_.size();
  }

  std::chrono::steady_clock::time_point start_time() const {
    return start_;
  }

  void flush(bool flush_complete_packets) {
    size_t off = 0;
    while (accum_.size() - off >= slab_bytes_) {
      encoder_.emit(accum_.data() + off, slab_bytes_, layout_, wire_q_, stats_);
      off += slab_bytes_;
    }
    if (flush_complete_packets) {
      const size_t complete = ((accum_.size() - off) / packet_) * packet_;
      if (complete > 0) {
        encoder_.emit(accum_.data() + off, complete, layout_, wire_q_, stats_);
        off += complete;
      }
    }
    if (off == accum_.size()) {
      accum_.clear();
    } else if (off > 0) {
      accum_.erase(accum_.begin(), accum_.begin() + static_cast<ptrdiff_t>(off));
      start_ = std::chrono::steady_clock::now();
    }
  }

  void clear() {
    accum_.clear();
  }

private:
  size_t packet_;
  size_t slab_bytes_;
  PacketLayout layout_;
  SlabEncoder encoder_;
  WireQueue &wire_q_;
  EncoderStats &stats_;
  std::vector<uint8_t> accum_;
  std::chrono::steady_clock::time_point start_{};
};

inline int connect_peer(const sockaddr_in &address, std::chrono::steady_clock::time_point deadline,
                        const volatile sig_atomic_t &interrupted) {
  while (!interrupted && std::chrono::steady_clock::now() < deadline) {
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    require(fd >= 0, "relay socket");
    int result = connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address));
    if (result < 0 && errno == EINPROGRESS) {
      pollfd p{fd, POLLOUT, 0};
      if (poll(&p, 1, 100) > 0) {
        int error = 0;
        socklen_t len = sizeof(error);
        if (!getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) && !error)
          result = 0;
      }
    }
    if (!result) {
      require(fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK) == 0, "relay blocking socket");
      auto remaining =
          std::chrono::duration_cast<std::chrono::seconds>(deadline - std::chrono::steady_clock::now()).count();
      socket_timeout(fd, std::max<long>(1, remaining));
      return fd;
    }
    close(fd);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  errno = ETIMEDOUT;
  require(false, "relay connect deadline");
  return -1;
}

inline bool read_control_profile(int control, uint32_t &channels, PacketLayout &layout) {
  uint32_t packet = 0;
  return get(control, channels) && get(control, packet) && get(control, layout.packge_num) &&
         get(control, layout.batch_bytes) && get(control, layout.entry_bytes) && layout.valid() &&
         packet == layout.packet_bytes();
}

inline bool wait_stream_start(int sock, const volatile sig_atomic_t &interrupted, const std::atomic<bool> &stopping,
                              const char *log_prefix = nullptr) {
  while (!interrupted && !stopping.load(std::memory_order_acquire)) {
    pollfd p{sock, POLLIN, 0};
    const int rc = poll(&p, 1, 100);
    if (rc < 0) {
      if (errno == EINTR)
        continue;
      shutdown(sock, SHUT_RDWR);
      return false;
    }
    if (rc == 0)
      continue;
    uint32_t start = 0;
    if (!get(sock, start) || start != STREAM_START) {
      if (log_prefix && !interrupted && !stopping.load(std::memory_order_acquire))
        fprintf(stderr, "%s unexpected stream handshake word %u\n", log_prefix, start);
      shutdown(sock, SHUT_RDWR);
      return false;
    }
    return true;
  }
  shutdown(sock, SHUT_RDWR);
  return false;
}

inline void get_process_cpu_times(double &user_s, double &sys_s) {
  struct rusage ru {};
  getrusage(RUSAGE_SELF, &ru);
  user_s = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6;
  sys_s = ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
}

inline void run_wire_sender(int sock, WireQueue &wire_q, const volatile sig_atomic_t &interrupted,
                            const std::atomic<bool> &stopping, bool keep_open_on_stop) {
  while (!interrupted && !stopping.load(std::memory_order_acquire)) {
    WireItem w;
    const auto st = wire_q.pop_wait(std::chrono::milliseconds(50), w);
    if (st == WireQueue::PopStatus::Idle) {
      pollfd p{sock, POLLIN, 0};
      if (poll(&p, 1, 0) > 0)
        break;
      continue;
    }
    if (st == WireQueue::PopStatus::Stopped) {
      if (!keep_open_on_stop)
        break;
      // Keep C2H socket open after clean ILA_TRIGGER stop so fork checkers
      // can finish draining before fpga-host closes the connection.
      pollfd p{sock, POLLIN, 0};
      if (poll(&p, 1, 50) > 0)
        break;
      continue;
    }

    pollfd p{sock, POLLIN, 0};
    if (poll(&p, 1, 0) > 0)
      break;
    if (!send_frame(sock, w.ftype, w.aux, w.payload.data(), static_cast<uint32_t>(w.payload.size())))
      break;
    if (w.ftype == FRAME_EOF && w.aux != ETIMEDOUT)
      break;
  }
}

template <typename RegReadFn, typename RegWriteFn, typename H2cWriteFn>
inline void serve_control_rpc(int control, const volatile sig_atomic_t &interrupted, RegReadFn &&reg_read,
                              RegWriteFn &&reg_write, H2cWriteFn &&h2c_write) {
  while (!interrupted) {
    pollfd p{control, POLLIN, 0};
    if (poll(&p, 1, 50) <= 0)
      continue;
    uint32_t op = 0, addr_or_sz = 0, value = 0;
    if (!get(control, op) || !get(control, addr_or_sz))
      break;
    if (op == READ32 || op == WRITE32) {
      require((addr_or_sz % 4) == 0, "relay unaligned MMIO");
      if (op == WRITE32)
        require(get(control, value), "relay write32 value");
      const uint32_t status = (op == WRITE32) ? reg_write(addr_or_sz, value) : reg_read(addr_or_sz, value);
      if (!put(control, status) || (op == READ32 && !put(control, value)))
        break;
    } else if (op == H2C) {
      require(addr_or_sz > 0 && addr_or_sz <= MAX_BLOCK, "relay H2C frame limit");
      void *raw = nullptr;
      const int alloc_status = posix_memalign(&raw, 4096, addr_or_sz);
      if (alloc_status)
        errno = alloc_status;
      require(!alloc_status, "relay H2C buffer");
      std::unique_ptr<void, decltype(&free)> buffer(raw, &free);
      if (!io(control, buffer.get(), addr_or_sz, false))
        break;
      size_t written = 0;
      const uint32_t status = h2c_write(buffer.get(), addr_or_sz, written);
      if (!put(control, status) || !put(control, static_cast<uint32_t>(written)))
        break;
    } else {
      errno = EPROTO;
      require(false, "relay unknown command");
    }
  }
}

} // namespace fpga_relay
#endif
