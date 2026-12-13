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
#include "wire.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <thread>
using namespace xdma_relay;

static volatile sig_atomic_t interrupted = 0;
static void interrupt(int) {
  interrupted = 1;
  cancelled = 1;
}
static void wake(int) {}
static std::atomic<bool> stopping{false};

struct RelayConfig {
  bool compress = false;
  bool force_raw = false;
  int level = 5;
  size_t batch_read = 64;
  size_t slab_pkts = 4096;
};

static int connect_peer(const sockaddr_in &address, std::chrono::steady_clock::time_point deadline) {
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

static bool unblock_sigusr1() {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGUSR1);
  return pthread_sigmask(SIG_UNBLOCK, &set, nullptr) == 0;
}

static void stream_v1(int sock, int device, size_t packet, bool compress) {
  std::mutex mutex;
  std::condition_variable ready;
  std::vector<char> queued;
  uint32_t error = 0;
  bool ended = false;
  std::atomic<bool> stop{false}, done{false};
  std::thread reader([&] {
    unblock_sigusr1();
    void *allocation = nullptr;
    int status = posix_memalign(&allocation, 4096, packet);
    if (status) {
      std::lock_guard<std::mutex> lock(mutex);
      error = status;
      ended = true;
      done = true;
      ready.notify_all();
      return;
    }
    while (!stop && !stopping && !interrupted) {
      ssize_t n = read(device, allocation, packet);
      if (n < 0 && errno == EINTR)
        continue;
      int device_error = n < 0 ? errno : 0;
      std::unique_lock<std::mutex> lock(mutex);
      ready.wait(lock, [&] { return stop || queued.size() + packet <= 1024 * 1024; });
      if (stop)
        break;
      if (n <= 0) {
        error = device_error;
        ended = n == 0 || device_error != ETIMEDOUT;
        ready.notify_all();
        if (ended)
          break;
        ready.wait(lock, [&] { return stop || !error; });
      } else {
        queued.insert(queued.end(), static_cast<char *>(allocation), static_cast<char *>(allocation) + n);
        ready.notify_all();
      }
    }
    free(allocation);
    done = true;
    ready.notify_all();
  });
  while (!interrupted && !stopping) {
    std::vector<char> batch;
    uint32_t event_error;
    bool eof;
    {
      std::unique_lock<std::mutex> lock(mutex);
      ready.wait_for(lock, std::chrono::milliseconds(1), [&] { return queued.size() >= 65536 || error || ended; });
      size_t count = std::min<size_t>(queued.size(), 65536);
      batch.assign(queued.begin(), queued.begin() + count);
      queued.erase(queued.begin(), queued.begin() + count);
      event_error = batch.empty() ? error : 0;
      if (batch.empty())
        error = 0;
      eof = ended && batch.empty();
      ready.notify_all();
    }
    pollfd p{sock, POLLIN, 0};
    if (poll(&p, 1, 0) > 0)
      break;
    if ((!batch.empty() || event_error || eof) && !block(sock, batch.data(), batch.size(), compress, event_error))
      break;
    if (eof)
      break;
  }
  {
    std::lock_guard<std::mutex> lock(mutex);
    stop = true;
  }
  ready.notify_all();
  while (!done) {
    pthread_kill(reader.native_handle(), SIGUSR1);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  reader.join();
  shutdown(sock, SHUT_WR);
}

static void stream_v2(int sock, int device, size_t packet, const RelayConfig &cfg) {
  tune_socket(sock, false);
  const size_t batch_pkts = std::max<size_t>(1, std::min<size_t>(cfg.batch_read, MAX_BLOCK / packet));
  const size_t read_bytes = batch_pkts * packet;
  const size_t max_slab_pkts = std::max<size_t>(1, MAX_BLOCK / packet);
  const size_t slab_pkts = std::max<size_t>(1, std::min<size_t>(cfg.slab_pkts, max_slab_pkts));
  const size_t slab_bytes = slab_pkts * packet;

  struct RawItem {
    std::vector<uint8_t> data;
    size_t accounted_bytes = 0;
    uint32_t error = 0;
    bool eof = false;
  };
  struct WireItem {
    uint32_t ftype = FRAME_EOF;
    uint32_t aux = 0;
    std::vector<uint8_t> payload;
    size_t accounted_bytes = 0;
  };

  constexpr size_t MAX_RAW_Q_BYTES = 32 * 1024 * 1024;
  constexpr size_t MAX_RAW_Q_ITEMS = 512;
  constexpr size_t MAX_WIRE_Q_BYTES = 16 * 1024 * 1024;
  constexpr size_t MAX_WIRE_Q_ITEMS = 64;

  std::mutex raw_mu, wire_mu;
  std::condition_variable raw_cv, wire_cv;
  std::deque<RawItem> raw_q;
  std::deque<WireItem> wire_q;
  std::vector<uint8_t> raw_stage, raw_spare;
  raw_stage.reserve(slab_bytes + read_bytes);
  raw_spare.reserve(slab_bytes + read_bytes);
  auto raw_stage_since = std::chrono::steady_clock::now();
  size_t raw_q_bytes = 0, wire_q_bytes = 0;
  bool raw_stop = false, wire_stop = false;
  std::atomic<bool> stop{false}, reader_done{false};

  auto request_stop = [&]() {
    stop.store(true, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lk(raw_mu);
      raw_stop = true;
    }
    raw_cv.notify_all();
    {
      std::lock_guard<std::mutex> lk(wire_mu);
      wire_stop = true;
    }
    wire_cv.notify_all();
  };

  std::atomic<uint64_t> total_raw_bytes{0}, total_wire_bytes{0};
  std::atomic<uint64_t> frames_mask{0}, frames_raw{0}, total_reads{0}, total_pkts_read{0};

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
      const bool was_empty = raw_stage.empty();
      if (was_empty)
        raw_stage_since = std::chrono::steady_clock::now();
      raw_stage.insert(raw_stage.end(), src, src + len);
      bool notify = was_empty;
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

  // Stage 2: Zero-schema MASK-COL compressor (independently flushes idle partial slabs after 15ms)
  std::thread compressor([&]() {
#ifndef NO_ZSTD_COMPRESSION
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    if (cctx) {
      ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, cfg.level);
      ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 0);
    }
#endif
    auto push_wire = [&](uint32_t ftype, uint32_t aux, std::vector<uint8_t> &&payload) {
      WireItem w;
      w.ftype = ftype;
      w.aux = aux;
      w.payload = std::move(payload);
      w.accounted_bytes = w.payload.capacity();
      std::unique_lock<std::mutex> lk(wire_mu);
      wire_cv.wait(lk, [&]() {
        return wire_stop || (wire_q.size() < MAX_WIRE_Q_ITEMS &&
                             (wire_q.empty() || wire_q_bytes + w.accounted_bytes <= MAX_WIRE_Q_BYTES));
      });
      if (!wire_stop) {
        wire_q_bytes += w.accounted_bytes;
        wire_q.push_back(std::move(w));
      }
      lk.unlock();
      wire_cv.notify_all();
    };

    std::vector<uint8_t> accum;
    accum.reserve(slab_bytes + read_bytes);
    auto accum_start = std::chrono::steady_clock::now();

    auto emit_slab = [&](const uint8_t *ptr, size_t chunk_sz) {
      total_raw_bytes.fetch_add(chunk_sz, std::memory_order_relaxed);
      bool encoded = false;
#ifndef NO_ZSTD_COMPRESSION
      if (cfg.compress && !cfg.force_raw && cctx && packet == 768 && (chunk_sz % 768) == 0) {
        std::vector<uint8_t> out;
        uint8_t first_idx = 0;
        if (encode_mask32_slab(ptr, static_cast<uint32_t>(chunk_sz / 768), cctx, out, first_idx)) {
          frames_mask.fetch_add(1, std::memory_order_relaxed);
          total_wire_bytes.fetch_add(12 + out.size(), std::memory_order_relaxed);
          push_wire(FRAME_MASK32, first_idx, std::move(out));
          encoded = true;
        }
      }
      if (!encoded && cfg.compress && cctx) {
        std::vector<uint8_t> out;
        if (zstd_oneshot_compress(cctx, ptr, chunk_sz, out) && out.size() < chunk_sz) {
          frames_raw.fetch_add(1, std::memory_order_relaxed);
          total_wire_bytes.fetch_add(12 + out.size(), std::memory_order_relaxed);
          push_wire(FRAME_RAW, static_cast<uint32_t>(chunk_sz), std::move(out));
          encoded = true;
        }
      }
#endif
      if (!encoded) {
        std::vector<uint8_t> out(ptr, ptr + chunk_sz);
        frames_raw.fetch_add(1, std::memory_order_relaxed);
        total_wire_bytes.fetch_add(12 + out.size(), std::memory_order_relaxed);
        push_wire(FRAME_RAW, 0, std::move(out));
      }
    };

    auto flush_accum = [&](bool force_all) {
      size_t off = 0;
      while (accum.size() - off >= slab_bytes) {
        emit_slab(accum.data() + off, slab_bytes);
        off += slab_bytes;
      }
      if (force_all && off < accum.size()) {
        emit_slab(accum.data() + off, accum.size() - off);
        off = accum.size();
      }
      if (off == accum.size()) {
        accum.clear();
      } else if (off > 0) {
        accum.erase(accum.begin(), accum.begin() + static_cast<ptrdiff_t>(off));
        accum_start = std::chrono::steady_clock::now();
      }
    };

    while (true) {
      RawItem item;
      bool got_item = false;
      bool timed_flush = false;
      {
        std::unique_lock<std::mutex> lk(raw_mu);
        auto wake_pred = [&]() { return raw_stop || !raw_q.empty() || raw_stage.size() >= slab_bytes; };
        if (accum.empty() && raw_stage.empty()) {
          raw_cv.wait(lk, [&]() { return wake_pred() || !raw_stage.empty(); });
        } else {
          auto base_t = accum.empty() ? raw_stage_since : accum_start;
          if (!accum.empty() && !raw_stage.empty() && raw_stage_since < base_t)
            base_t = raw_stage_since;
          raw_cv.wait_until(lk, base_t + std::chrono::milliseconds(15), wake_pred);
        }
        if (!raw_q.empty()) {
          item = std::move(raw_q.front());
          raw_q.pop_front();
          raw_q_bytes -= item.accounted_bytes;
          got_item = true;
        } else if (!raw_stage.empty() &&
                   (raw_stage.size() >= slab_bytes || raw_stop ||
                    std::chrono::steady_clock::now() - raw_stage_since >= std::chrono::milliseconds(15))) {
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
          if (accum.empty())
            accum_start = std::chrono::steady_clock::now();
          accum.insert(accum.end(), item.data.begin(), item.data.end());
          if (item.data.capacity() >= slab_bytes + read_bytes) {
            std::lock_guard<std::mutex> lk(raw_mu);
            if (raw_spare.capacity() < slab_bytes + read_bytes) {
              item.data.clear();
              raw_spare = std::move(item.data);
            }
          }
          if (accum.size() >= slab_bytes)
            flush_accum(false);
          else if (timed_flush)
            flush_accum(true);
        }
        if (item.error || item.eof) {
          flush_accum(true);
          push_wire(FRAME_EOF, item.error, {});
          if (item.eof)
            break;
        }
      } else if (!accum.empty() &&
                 std::chrono::steady_clock::now() - accum_start >= std::chrono::milliseconds(15)) {
        flush_accum(true);
      }
    }
    flush_accum(true);
#ifndef NO_ZSTD_COMPRESSION
    if (cctx)
      ZSTD_freeCCtx(cctx);
#endif
  });

  // Stage 3: TCP sender
  while (!interrupted && !stopping) {
    WireItem w;
    {
      std::unique_lock<std::mutex> lk(wire_mu);
      if (!wire_cv.wait_for(lk, std::chrono::milliseconds(50), [&]() { return wire_stop || !wire_q.empty(); })) {
        pollfd p{sock, POLLIN, 0};
        if (poll(&p, 1, 0) > 0)
          break;
        continue;
      }
      if (wire_stop && wire_q.empty())
        break;
      w = std::move(wire_q.front());
      wire_q.pop_front();
      wire_q_bytes -= w.accounted_bytes;
    }
    wire_cv.notify_all();

    pollfd p{sock, POLLIN, 0};
    if (poll(&p, 1, 0) > 0)
      break;
    if (!send_frame(sock, w.ftype, w.aux, w.payload.data(), static_cast<uint32_t>(w.payload.size())))
      break;
    if (w.ftype == FRAME_EOF && w.aux != ETIMEDOUT)
      break;
  }

  request_stop();
  while (!reader_done.load(std::memory_order_acquire)) {
    pthread_kill(reader.native_handle(), SIGUSR1);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  reader.join();
  compressor.join();
  shutdown(sock, SHUT_WR);

  struct rusage ru {};
  getrusage(RUSAGE_SELF, &ru);
  double u_s = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6;
  double s_s = ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
  double raw_mb = total_raw_bytes.load() / (1024.0 * 1024.0);
  double wire_mb = total_wire_bytes.load() / (1024.0 * 1024.0);
  double ratio = wire_mb > 0 ? raw_mb / wire_mb : 0.0;
  double avg_pkts = total_reads.load() ? static_cast<double>(total_pkts_read.load()) / total_reads.load() : 0.0;
  fprintf(stderr,
          "[relay-mask] level=%d batch=%zu slab=%zu | raw=%.2fMB wire=%.2fMB ratio=%.2fx | "
          "reads=%llu avg_pkts=%.1f | cpu_user=%.2fs cpu_sys=%.2fs | frames mask=%llu raw=%llu\n",
          cfg.level, batch_pkts, slab_pkts, raw_mb, wire_mb, ratio,
          static_cast<unsigned long long>(total_reads.load()), avg_pkts, u_s, s_s,
          static_cast<unsigned long long>(frames_mask.load()), static_cast<unsigned long long>(frames_raw.load()));
}

static void stream(int sock, int device, size_t packet, RelayConfig cfg) {
  uint32_t start = 0;
  if (!get(sock, start)) {
    shutdown(sock, SHUT_RDWR);
    return;
  }
  if (start == STREAM_START_V1) {
    stream_v1(sock, device, packet, cfg.compress);
  } else if (start == STREAM_START_V2) {
    stream_v2(sock, device, packet, cfg);
  } else {
    shutdown(sock, SHUT_RDWR);
  }
}

int main(int argc, char **argv) {
  const char *ip = nullptr, *token_path = nullptr, *prefix = "/dev/xdma0";
  unsigned port = 0, timeout = 120;
  RelayConfig cfg;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--zstd") {
      cfg.compress = true;
      continue;
    }
    if (arg == "--raw") {
      cfg.force_raw = true;
      continue;
    }
    if (arg == "--help") {
      puts("fpga-xdma-relay --connect IPv4 --port N --token-file PATH [--zstd] [--raw] "
           "[--level N] [--batch-read N] [--slab-pkts N] [--connect-timeout SECONDS] [--device-prefix PATH]");
      return 0;
    }
    if (++i == argc) {
      fprintf(stderr, "missing relay option value\n");
      return 2;
    }
    if (arg == "--connect")
      ip = argv[i];
    else if (arg == "--token-file")
      token_path = argv[i];
    else if (arg == "--device-prefix")
      prefix = argv[i];
    else if (arg == "--port" || arg == "--connect-timeout" || arg == "--level" || arg == "--batch-read" ||
             arg == "--slab-pkts") {
      char *end = nullptr;
      unsigned long value = strtoul(argv[i], &end, 10);
      if (!end || *end || !value)
        return 2;
      if (arg == "--port") {
        if (value > 65535)
          return 2;
        port = value;
      } else if (arg == "--connect-timeout") {
        if (value > 65535)
          return 2;
        timeout = value;
      } else if (arg == "--level") {
        if (value > 19)
          return 2;
        cfg.level = static_cast<int>(value);
      } else if (arg == "--batch-read") {
        cfg.batch_read = value;
      } else if (arg == "--slab-pkts") {
        cfg.slab_pkts = value;
      }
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
    std::string token = token_file(token_path);
    sockaddr_in address = endpoint(ip, port);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout);
    control = connect_peer(address, deadline);
    tune_socket(control, true);
    require(authenticate(control, token, false), "relay authenticate control");
    uint32_t channels, packet;
    require(get(control, channels) && get(control, packet) && channels && channels <= 16 && packet &&
                packet <= MAX_PACKET,
            "relay profile");
    std::string device_prefix = prefix;
    user = open((device_prefix + "_user").c_str(), O_RDWR | O_SYNC | O_CLOEXEC);
    require(put(control, user < 0 ? errno : 0) && user >= 0, "relay open user");
    for (unsigned i = 0; i < channels; ++i) {
      int sock = connect_peer(address, deadline);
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
      workers.emplace_back(stream, sockets[i], devices[i], packet, cfg);
    while (!interrupted) {
      pollfd p{control, POLLIN, 0};
      if (poll(&p, 1, 100) <= 0)
        continue;
      uint32_t op, address_or_size, value = 0;
      if (!get(control, op) || !get(control, address_or_size))
        break;
      if (op == READ32 || op == WRITE32) {
        require(address_or_size % 4 == 0, "relay unaligned MMIO");
        if (op == WRITE32)
          require(get(control, value), "relay write32 value");
        off_t base = address_or_size & ~uint32_t(4095);
        void *mapped = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, user, base);
        uint32_t status = mapped == MAP_FAILED ? errno : 0;
        if (!status) {
          volatile uint32_t *reg =
              reinterpret_cast<volatile uint32_t *>(static_cast<char *>(mapped) + (address_or_size & 4095));
          if (op == WRITE32)
            *reg = value;
          else
            value = *reg;
          munmap(mapped, 4096);
        }
        if (!put(control, status) || (op == READ32 && !put(control, value)))
          break;
      } else if (op == H2C) {
        require(address_or_size && address_or_size <= MAX_BLOCK, "relay H2C frame limit");
        void *buffer = nullptr;
        int status = posix_memalign(&buffer, 4096, address_or_size);
        require(!status, "relay H2C buffer");
        if (!io(control, buffer, address_or_size, false)) {
          free(buffer);
          break;
        }
        if (h2c < 0)
          h2c = open((device_prefix + "_h2c_0").c_str(), O_WRONLY | O_CLOEXEC);
        status = h2c < 0 ? errno : 0;
        size_t written = 0;
        while (!status && written < address_or_size && !interrupted) {
          ssize_t n = write(h2c, static_cast<char *>(buffer) + written, address_or_size - written);
          if (n < 0 && errno == EINTR)
            continue;
          if (n <= 0) {
            status = n < 0 ? errno : EIO;
            break;
          }
          written += n;
        }
        free(buffer);
        if (!put(control, status) || !put(control, written))
          break;
      } else {
        errno = EPROTO;
        require(false, "relay unknown command");
      }
    }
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
