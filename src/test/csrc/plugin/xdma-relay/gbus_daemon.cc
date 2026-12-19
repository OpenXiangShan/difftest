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
// UVHS GBus-backed relay daemon speaking the xdma-relay framed wire protocol.
// Runs locally on the UVHS runtime machine against libuvgbus.so (127.0.0.1),
// decodes Z16 dual-slot C2H frames into native FpgaPackgeHead packets,
// compresses slabs with MASK-COL + ZSTD, and streams over TCP to standard
// fpga-host (XdmaRelayClient) on a compute machine with no libuvgbus.so
// dependency.

#include "uvaps_gbus_runtime.h"
#include "wire.h"
#include "z16_decode.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <mutex>
#include <signal.h>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace xdma_relay;

namespace {

// Fixed UVHS GeneralBus / GeneralBD endpoint topology (matches uvhs-gbus/gbus_transport.cpp).
constexpr uint8_t GBUS_PROTOTYPING_INSTANCE = 0;
constexpr uint8_t GBUS_CONFIG_INSTANCE = 0;
constexpr uint8_t GBUS_DDR_INSTANCE = 0;
constexpr uint8_t GBUS_CHANNEL = 0;
constexpr uint8_t GBUS_PORT = 0;
constexpr uint64_t GBUS_CONFIG_BASE = 0x1000ULL;
constexpr uint64_t GBUS_H2C_CHUNK_BYTES = 262144ULL; // 256 KiB (<= 0x7ffe0 SDK/AXI cap)

constexpr uint64_t GBUS_REG_C2H_STATUS = 0x1200ULL;
constexpr uint64_t GBUS_REG_C2H_CTRL = 0x1204ULL;
constexpr uint64_t GBUS_REG_C2H_ID = 0x1208ULL;
constexpr uint64_t GBUS_REG_C2H_GEOMETRY = 0x120cULL;
constexpr uint64_t GBUS_REG_C2H_AVAILABLE = 0x123cULL;
constexpr uint64_t GBUS_REG_C2H_SLOT_NEXT_SEQ = 0x1250ULL;
constexpr uint64_t GBUS_REG_C2H_SLOT_PROD_SEQ = 0x1254ULL;

constexpr uint32_t GBUS_C2H_STATUS_PRESENT = 1U << 31;
constexpr uint32_t GBUS_C2H_STATUS_FRAME_ERROR = 1U << 30;
constexpr uint32_t GBUS_C2H_STATUS_PROTOCOL_ERROR = 1U << 29;
constexpr uint32_t GBUS_C2H_STATUS_ENABLED = 1U << 7;

constexpr uint32_t GBUS_C2H_CTRL_ENABLE = 1U << 0;
constexpr uint32_t GBUS_C2H_CTRL_ARMED = 1U << 1;

constexpr uint32_t GBUS_C2H_SLOT_ID_MAGIC = 0x47425332U;   // Dual-slot Z16 C2H endpoint ID ("GBS2")
constexpr uint32_t GBUS_C2H_SLOT_HEADER_TAG = 0x534c5431U; // ASCII "SLT1"
constexpr uint64_t GBUS_C2H_SLOT_APERTURE = 0x0fb00000ULL;
constexpr uint32_t GBUS_C2H_SLOT_STRIDE = 0x00080000U;
constexpr uint32_t GBUS_C2H_SLOT_FRAMES = 960U;
constexpr uint32_t GBUS_C2H_SLOT_FRAME_BYTES = Z16Decoder::wire_bytes;
constexpr uint32_t GBUS_C2H_SLOT_HEADER_BYTES = 32U;
constexpr uint32_t GBUS_C2H_SLOT_READ_BYTES =
    GBUS_C2H_SLOT_HEADER_BYTES + GBUS_C2H_SLOT_FRAMES * GBUS_C2H_SLOT_FRAME_BYTES;
constexpr uint32_t GBUS_C2H_EXPECTED_GEOMETRY = (GBUS_C2H_SLOT_FRAMES << 16) | GBUS_C2H_SLOT_FRAME_BYTES;
constexpr uint32_t GBUS_C2H_PACKGE_NUM = 8U;
constexpr uint32_t GBUS_C2H_BATCH_BYTES = 64U;
constexpr uint32_t GBUS_C2H_ENTRY_BYTES = 96U;
constexpr uint32_t GBUS_C2H_IDLE_TIMEOUT_SEC = 30U;
constexpr uint32_t GBUS_C2H_POLL_US = 100U;
constexpr uint32_t GBUS_C2H_SLOT_READ_RETRIES = 2U;

constexpr uint32_t HOST_IO_CFG_RESET_ADDR = 0x00U;
constexpr uint32_t HOST_IO_ILA_TRIGGER_ADDR = 0x0cU;
constexpr uint32_t HOST_IO_MEM_H2C_ADDR = 0x28U;

static_assert(GBUS_C2H_PACKGE_NUM * GBUS_C2H_ENTRY_BYTES == Z16Decoder::native_bytes);
static_assert(GBUS_C2H_SLOT_READ_BYTES % 32 == 0);
static_assert(GBUS_H2C_CHUNK_BYTES % 32 == 0 && GBUS_H2C_CHUNK_BYTES <= 0x7ffe0ULL);
static_assert(GBUS_C2H_SLOT_APERTURE % GBUS_H2C_CHUNK_BYTES == 0);

enum class SlotDmaStatus { Ok, SdkError, FileError };

volatile sig_atomic_t interrupted = 0;
void handle_sig(int) {
  interrupted = 1;
  cancelled = 1;
}

uint64_t monotonic_us() {
  using Clock = std::chrono::steady_clock;
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count());
}

uint32_t load_le32_vec(const std::vector<uint8_t> &v) {
  return static_cast<uint32_t>(v[0]) | (static_cast<uint32_t>(v[1]) << 8) | (static_cast<uint32_t>(v[2]) << 16) |
         (static_cast<uint32_t>(v[3]) << 24);
}

std::vector<uint8_t> store_le32_vec(uint32_t v) {
  return {
      static_cast<uint8_t>(v & 0xffU),
      static_cast<uint8_t>((v >> 8) & 0xffU),
      static_cast<uint8_t>((v >> 16) & 0xffU),
      static_cast<uint8_t>((v >> 24) & 0xffU),
  };
}

bool all_zero(const uint8_t *first, const uint8_t *last) {
  return std::all_of(first, last, [](uint8_t b) { return b == 0; });
}

bool validate_slot_frames(const uint8_t *slot_data, uint32_t expected_seq, uint32_t valid_frames, uint8_t &frame_seq) {
  for (uint32_t i = 0; i < valid_frames; ++i) {
    const uint8_t *frame = slot_data + GBUS_C2H_SLOT_HEADER_BYTES + static_cast<size_t>(i) * GBUS_C2H_SLOT_FRAME_BYTES;
    const unsigned words = static_cast<unsigned>(frame[1]) | (static_cast<unsigned>(frame[2]) << 8);
    if (frame[0] != frame_seq) {
      fprintf(stderr, "[gbus-relay] frame sequence mismatch slot_seq=%u frame=%u expected=%u actual=%u\n", expected_seq,
              i, frame_seq, frame[0]);
      return false;
    }
    if (frame[3] != 2 || !words || words > 256 || !all_zero(frame + 4, frame + GBUS_C2H_SLOT_HEADER_BYTES) ||
        !all_zero(frame + GBUS_C2H_SLOT_HEADER_BYTES + 2 * words, frame + GBUS_C2H_SLOT_FRAME_BYTES)) {
      fprintf(stderr, "[gbus-relay] invalid Z16 frame header/tail slot_seq=%u frame=%u unit=%u words=%u\n",
              expected_seq, i, frame[3], words);
      return false;
    }
    ++frame_seq;
  }
  return true;
}

struct RelayConfig {
  bool compress = true;
  bool force_raw = false;
  int level = 1;
  size_t slab_pkts = 1920; // 2 GBus slots
  uint8_t board = 0;
  uint8_t fpga = 2;
  std::string gbus_host = "127.0.0.1";
};

struct GbusContext {
  std::recursive_mutex mu;
  uint8_t board = 0;
  uint8_t fpga = 2;
  bool initialized = false;
  std::atomic<bool> c2h_active{false};
  std::atomic<bool> c2h_stop{false};
  uint64_t h2c_offset = 0;

  bool reg_read(uint64_t offset, uint32_t &out) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    std::vector<uint8_t> data;
    const int rc =
        gbus_read(GBUS_PROTOTYPING_INSTANCE, board, fpga, GBUS_CONFIG_INSTANCE, GBUS_CONFIG_BASE + offset, 1, data);
    if (rc != 1 || data.size() != 4)
      return false;
    out = load_le32_vec(data);
    return true;
  }

  bool reg_write(uint64_t offset, uint32_t value) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    auto data = store_le32_vec(value);
    const int rc =
        gbus_write(GBUS_PROTOTYPING_INSTANCE, board, fpga, GBUS_CONFIG_INSTANCE, GBUS_CONFIG_BASE + offset, 1, data);
    return rc == 1;
  }

  bool probe() {
    uint32_t id = 0, geometry = 0;
    if (!reg_read(GBUS_REG_C2H_ID, id)) {
      fprintf(stderr, "[gbus-relay] failed to read C2H ID\n");
      return false;
    }
    if (id != GBUS_C2H_SLOT_ID_MAGIC) {
      fprintf(stderr, "[gbus-relay] unexpected C2H ID=0x%08x (expected 0x%08x)\n", id, GBUS_C2H_SLOT_ID_MAGIC);
      return false;
    }
    if (!reg_read(GBUS_REG_C2H_GEOMETRY, geometry)) {
      fprintf(stderr, "[gbus-relay] failed to read C2H geometry\n");
      return false;
    }
    if (geometry != GBUS_C2H_EXPECTED_GEOMETRY) {
      fprintf(stderr, "[gbus-relay] C2H geometry mismatch got=0x%08x expected=0x%08x\n", geometry,
              GBUS_C2H_EXPECTED_GEOMETRY);
      return false;
    }
    fprintf(stderr, "[gbus-relay] GBus C2H ready board=%u fpga=%u frames=%u frame_bytes=%u slot_bytes=%u\n", board,
            fpga, GBUS_C2H_SLOT_FRAMES, GBUS_C2H_SLOT_FRAME_BYTES, GBUS_C2H_SLOT_READ_BYTES);
    return true;
  }

  bool diagnostics(uint32_t &status, uint32_t &pending, uint32_t &next_seq, uint32_t &prod_seq) {
    return reg_read(GBUS_REG_C2H_STATUS, status) && reg_read(GBUS_REG_C2H_AVAILABLE, pending) &&
           reg_read(GBUS_REG_C2H_SLOT_NEXT_SEQ, next_seq) && reg_read(GBUS_REG_C2H_SLOT_PROD_SEQ, prod_seq);
  }

  bool arm_c2h(unsigned &attempts) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    attempts = 0;
    while (!interrupted && !c2h_stop.load(std::memory_order_acquire)) {
      if (!reg_write(GBUS_REG_C2H_CTRL, GBUS_C2H_CTRL_ENABLE))
        return false;
      ++attempts;
      uint32_t ctrl = 0;
      if (!reg_read(GBUS_REG_C2H_CTRL, ctrl))
        return false;
      if (ctrl & GBUS_C2H_CTRL_ARMED)
        return true;
      if (std::chrono::steady_clock::now() >= deadline)
        break;
      usleep(1000);
    }
    return false;
  }

  SlotDmaStatus dma_read_file(uint64_t offset, uint32_t bytes, const std::string &path, std::vector<uint8_t> &out) {
    ::unlink(path.c_str());
    int rc;
    {
      std::lock_guard<std::recursive_mutex> lk(mu);
      rc = gbus_dma_read(GBUS_PROTOTYPING_INSTANCE, board, fpga, GBUS_DDR_INSTANCE, offset, bytes, GBUS_CHANNEL,
                         GBUS_PORT, path, 0);
    }
    if (rc != 1)
      return SlotDmaStatus::SdkError;
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0)
      return SlotDmaStatus::FileError;
    struct stat st {};
    if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(bytes)) {
      ::close(fd);
      ::unlink(path.c_str());
      return SlotDmaStatus::FileError;
    }
    out.resize(bytes);
    size_t got = 0;
    while (got < bytes) {
      ssize_t n = ::pread(fd, out.data() + got, bytes - got, static_cast<off_t>(got));
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0) {
        ::close(fd);
        ::unlink(path.c_str());
        return SlotDmaStatus::FileError;
      }
      got += static_cast<size_t>(n);
    }
    ::close(fd);
    ::unlink(path.c_str());
    return SlotDmaStatus::Ok;
  }

  bool h2c_write(const uint8_t *buf, size_t size) {
    if (size == 0 || (size % 32) != 0)
      return false;
    std::lock_guard<std::recursive_mutex> lk(mu);
    for (size_t off = 0; off < size; off += GBUS_H2C_CHUNK_BYTES) {
      const size_t chunk = std::min<size_t>(GBUS_H2C_CHUNK_BYTES, size - off);
      const uint64_t wire_offset = h2c_offset % GBUS_C2H_SLOT_APERTURE;
      std::vector<uint8_t> data(buf + off, buf + off + chunk);
      if (gbus_dma_write(GBUS_PROTOTYPING_INSTANCE, board, fpga, GBUS_DDR_INSTANCE, wire_offset, chunk, GBUS_CHANNEL,
                         GBUS_PORT, data) != 1) {
        return false;
      }
      h2c_offset += chunk;
    }
    return true;
  }
};

std::string create_dma_dir() {
  std::vector<std::string> dirs;
  if (const char *tmp = std::getenv("TMPDIR"); tmp && *tmp)
    dirs.emplace_back(tmp);
  for (const char *fallback: {"/dev/shm", "/tmp"}) {
    if (std::find(dirs.begin(), dirs.end(), fallback) == dirs.end())
      dirs.emplace_back(fallback);
  }
  for (const auto &dir: dirs) {
    std::string tmpl = dir + "/gbus-relay-XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (::mkdtemp(buf.data()) != nullptr)
      return std::string(buf.data());
  }
  return {};
}

int connect_peer(const sockaddr_in &address, std::chrono::steady_clock::time_point deadline) {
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

void run_c2h_stream(int sock, GbusContext &gbus, const PacketLayout &layout, const RelayConfig &cfg,
                    std::atomic<bool> &stopping) {
  tune_socket(sock, false);
  const size_t packet = layout.packet_bytes();
  const size_t max_slab_pkts = std::max<size_t>(1, MAX_BLOCK / packet);
  const size_t slab_pkts = std::max<size_t>(1, std::min<size_t>(cfg.slab_pkts, max_slab_pkts));
  const size_t slab_bytes = slab_pkts * packet;

  struct SlotItem {
    uint32_t seq = 0;
    uint32_t valid_frames = 0;
    std::vector<uint8_t> payload; // valid_frames * GBUS_C2H_SLOT_FRAME_BYTES
    uint32_t error = 0;
    bool eof = false;
  };
  struct WireItem {
    uint32_t ftype = FRAME_EOF;
    uint32_t aux = 0;
    std::vector<uint8_t> payload;
    size_t accounted_bytes = 0;
  };

  constexpr size_t MAX_SLOT_Q = 64;
  constexpr size_t MAX_WIRE_Q_BYTES = 16 * 1024 * 1024;
  constexpr size_t MAX_WIRE_Q_ITEMS = 64;

  std::mutex slot_mu, wire_mu;
  std::condition_variable slot_cv, wire_cv;
  std::deque<SlotItem> slot_q;
  std::deque<WireItem> wire_q;
  size_t wire_q_bytes = 0;
  bool slot_stop = false, wire_stop = false;

  auto request_stop = [&]() {
    gbus.c2h_stop.store(true, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lk(slot_mu);
      slot_stop = true;
    }
    slot_cv.notify_all();
    {
      std::lock_guard<std::mutex> lk(wire_mu);
      wire_stop = true;
    }
    wire_cv.notify_all();
  };

  std::atomic<uint64_t> total_slots{0}, total_z16_bytes{0}, total_dma_us{0}, total_consume_us{0};
  std::atomic<uint64_t> total_raw_bytes{0}, total_wire_bytes{0}, frames_mask{0}, frames_raw{0};
  const auto stream_t0 = std::chrono::steady_clock::now();

  // Stage 1: local GBus dual-slot DMA reader
  std::thread reader([&]() {
    const std::string dma_dir = create_dma_dir();
    if (dma_dir.empty()) {
      fprintf(stderr, "[gbus-relay] failed to create temporary DMA directory\n");
      std::lock_guard<std::mutex> lk(slot_mu);
      slot_q.push_back(SlotItem{0, 0, {}, EIO, true});
      slot_cv.notify_all();
      return;
    }
    const std::string dma_path = dma_dir + "/slot.bin";

    unsigned arm_attempts = 0;
    if (!gbus.arm_c2h(arm_attempts)) {
      fprintf(stderr, "[gbus-relay] arm C2H failed (attempts=%u)\n", arm_attempts);
      ::unlink(dma_path.c_str());
      ::rmdir(dma_dir.c_str());
      std::lock_guard<std::mutex> lk(slot_mu);
      slot_q.push_back(SlotItem{0, 0, {}, EIO, true});
      slot_cv.notify_all();
      return;
    }
    gbus.c2h_active.store(true, std::memory_order_release);
    fprintf(stderr, "[gbus-relay] C2H armed attempts=%u\n", arm_attempts);

    uint32_t expected = 0;
    uint8_t frame_seq = 0;
    bool terminal_error = false;
    std::vector<uint8_t> slot;
    auto last_progress = std::chrono::steady_clock::now();
    auto push_slot_error = [&](uint32_t err, bool is_eof) {
      std::lock_guard<std::mutex> lk(slot_mu);
      if (err == ETIMEDOUT && !is_eof && !slot_q.empty() && slot_q.back().payload.empty() &&
          slot_q.back().error == ETIMEDOUT && !slot_q.back().eof) {
        return; // coalesce adjacent idle timeouts
      }
      if (is_eof)
        terminal_error = true;
      slot_q.push_back(SlotItem{expected, 0, {}, err, is_eof});
      slot_cv.notify_all();
    };

    while (!gbus.c2h_stop.load(std::memory_order_acquire) && !stopping.load(std::memory_order_acquire) &&
           !interrupted) {
      const uint32_t index = expected & 1U;
      const uint64_t offset = GBUS_C2H_SLOT_APERTURE + static_cast<uint64_t>(index) * GBUS_C2H_SLOT_STRIDE;

      bool got = false;
      uint32_t valid = 0;
      unsigned reset_retries = 0;
      bool saw_published = false;
      unsigned published_dma_errors = 0;

      while (!gbus.c2h_stop.load(std::memory_order_acquire) && !stopping.load(std::memory_order_acquire) &&
             !interrupted) {
        const uint64_t t_dma = monotonic_us();
        const SlotDmaStatus dma_status = gbus.dma_read_file(offset, GBUS_C2H_SLOT_READ_BYTES, dma_path, slot);
        total_dma_us.fetch_add(monotonic_us() - t_dma, std::memory_order_relaxed);
        if (dma_status == SlotDmaStatus::FileError) {
          fprintf(stderr, "[gbus-relay] local DMA file read/stat error at slot_seq=%u: %s\n", expected,
                  strerror(errno ? errno : EIO));
          push_slot_error(EIO, true);
          goto cleanup_reader;
        }
        if (dma_status == SlotDmaStatus::SdkError) {
          if (gbus.c2h_stop.load(std::memory_order_acquire) || stopping.load(std::memory_order_acquire) || interrupted)
            break;
          uint32_t diag_status = 0, diag_pending = 0, diag_next = 0, diag_prod = 0;
          if (!gbus.diagnostics(diag_status, diag_pending, diag_next, diag_prod)) {
            fprintf(stderr, "[gbus-relay] dma_read_file failed and diagnostics unavailable at slot_seq=%u\n", expected);
            push_slot_error(EIO, true);
            goto cleanup_reader;
          }
          if (!(diag_status & GBUS_C2H_STATUS_PRESENT) ||
              (diag_status & (GBUS_C2H_STATUS_FRAME_ERROR | GBUS_C2H_STATUS_PROTOCOL_ERROR)) ||
              diag_next != expected || (expected > 0 && !(diag_status & GBUS_C2H_STATUS_ENABLED))) {
            fprintf(stderr,
                    "[gbus-relay] C2H hardware/desync error slot_seq=%u status=0x%08x pending=%u next=%u prod=%u\n",
                    expected, diag_status, diag_pending, diag_next, diag_prod);
            push_slot_error(EIO, true);
            goto cleanup_reader;
          }
          if (diag_pending > 0) {
            if (!saw_published) {
              saw_published = true;
            } else if (++published_dma_errors > GBUS_C2H_SLOT_READ_RETRIES) {
              fprintf(stderr, "[gbus-relay] persistent DMA error on published slot_seq=%u\n", expected);
              push_slot_error(EIO, true);
              goto cleanup_reader;
            }
            usleep(GBUS_C2H_POLL_US);
            continue;
          }
          if (std::chrono::steady_clock::now() - last_progress >= std::chrono::seconds(GBUS_C2H_IDLE_TIMEOUT_SEC)) {
            fprintf(stderr, "[gbus-relay] C2H idle timeout waiting for slot_seq=%u status=0x%08x; continuing\n",
                    expected, diag_status);
            push_slot_error(ETIMEDOUT, false);
            last_progress = std::chrono::steady_clock::now();
          }
          if (expected == 0 && !(diag_status & GBUS_C2H_STATUS_ENABLED))
            gbus.reg_write(GBUS_REG_C2H_CTRL, GBUS_C2H_CTRL_ENABLE);
          usleep(GBUS_C2H_POLL_US);
          continue;
        }
        const uint32_t tag = get_le32(slot.data());
        const uint32_t hseq = get_le32(slot.data() + 4);
        valid = get_le32(slot.data() + 8);
        const bool ztail = all_zero(slot.data() + 12, slot.data() + GBUS_C2H_SLOT_HEADER_BYTES);
        if (tag == GBUS_C2H_SLOT_HEADER_TAG && hseq == expected && valid >= 1 && valid <= GBUS_C2H_SLOT_FRAMES &&
            ztail) {
          got = true;
          last_progress = std::chrono::steady_clock::now();
          break;
        }
        if (expected == 0 && all_zero(slot.data(), slot.data() + GBUS_C2H_SLOT_HEADER_BYTES) && reset_retries < 16) {
          ++reset_retries;
          gbus.reg_write(GBUS_REG_C2H_CTRL, GBUS_C2H_CTRL_ENABLE);
          usleep(1000);
          continue;
        }
        fprintf(stderr, "[gbus-relay] invalid slot header seq=%u tag=0x%08x hseq=%u valid=%u\n", expected, tag, hseq,
                valid);
        push_slot_error(EIO, true);
        goto cleanup_reader;
      }
      if (!got)
        break;

      // Validate all Z16 frame headers, sequence numbers, and zero tails before
      // surrendering slot ownership back to RTL via CONSUME.
      if (!validate_slot_frames(slot.data(), expected, valid, frame_seq)) {
        push_slot_error(EIO, true);
        goto cleanup_reader;
      }

      // Immediately return the validated slot so RTL starts refilling while Stage 2 decodes/compresses.
      const uint64_t t_con = monotonic_us();
      const bool con_ok = gbus.reg_write(GBUS_REG_C2H_AVAILABLE, expected);
      total_consume_us.fetch_add(monotonic_us() - t_con, std::memory_order_relaxed);
      if (!con_ok) {
        if (!gbus.c2h_stop.load(std::memory_order_acquire) && !stopping.load(std::memory_order_acquire) &&
            !interrupted) {
          fprintf(stderr, "[gbus-relay] CONSUME write failed at slot_seq=%u\n", expected);
          push_slot_error(EIO, true);
        }
        break;
      }

      const size_t valid_bytes = static_cast<size_t>(valid) * GBUS_C2H_SLOT_FRAME_BYTES;
      SlotItem item;
      item.seq = expected;
      item.valid_frames = valid;
      item.payload.assign(slot.begin() + GBUS_C2H_SLOT_HEADER_BYTES,
                          slot.begin() + GBUS_C2H_SLOT_HEADER_BYTES + static_cast<ptrdiff_t>(valid_bytes));

      total_slots.fetch_add(1, std::memory_order_relaxed);
      total_z16_bytes.fetch_add(GBUS_C2H_SLOT_READ_BYTES, std::memory_order_relaxed);
      ++expected;

      {
        std::unique_lock<std::mutex> lk(slot_mu);
        slot_cv.wait(lk, [&]() { return slot_stop || slot_q.size() < MAX_SLOT_Q; });
        if (slot_stop)
          break;
        slot_q.push_back(std::move(item));
      }
      slot_cv.notify_all();
    }

    if (!terminal_error && !stopping.load(std::memory_order_acquire) && !interrupted && expected > 0) {
      uint32_t diag_status = 0, diag_pending = 0, diag_next = 0, diag_prod = 0;
      if (!gbus.diagnostics(diag_status, diag_pending, diag_next, diag_prod) ||
          (diag_status & (GBUS_C2H_STATUS_FRAME_ERROR | GBUS_C2H_STATUS_PROTOCOL_ERROR)) || diag_next != expected) {
        fprintf(stderr,
                "[gbus-relay] final CONSUME verification failed expected=%u status=0x%08x next=%u prod=%u\n",
                expected, diag_status, diag_next, diag_prod);
        push_slot_error(EIO, true);
      }
    }

  cleanup_reader:
    gbus.c2h_active.store(false, std::memory_order_release);
    ::unlink(dma_path.c_str());
    ::rmdir(dma_dir.c_str());
    {
      std::lock_guard<std::mutex> lk(slot_mu);
      slot_stop = true;
    }
    slot_cv.notify_all();
  });

  // Stage 2: Z16 decode -> native FpgaPackgeHead -> MASK-COL/ZSTD slab encoder
  std::thread compressor([&]() {
#ifndef NO_ZSTD_COMPRESSION
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    if (cctx) {
      ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, cfg.level);
      ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 0);
    }
#endif
    Z16Decoder decoder;
    std::vector<uint8_t> accum;
    accum.reserve(slab_bytes + static_cast<size_t>(GBUS_C2H_SLOT_FRAMES) * packet);
    auto accum_start = std::chrono::steady_clock::now();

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

    auto emit_slab = [&](const uint8_t *ptr, size_t chunk_sz) {
      total_raw_bytes.fetch_add(chunk_sz, std::memory_order_relaxed);
      bool encoded = false;
#ifndef NO_ZSTD_COMPRESSION
      if (cfg.compress && !cfg.force_raw && cctx && layout.supports_mask32() && (chunk_sz % packet) == 0) {
        std::vector<uint8_t> out;
        uint8_t first_idx = 0;
        if (encode_mask32_slab(ptr, static_cast<uint32_t>(chunk_sz / packet), layout, cctx, out, first_idx)) {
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
      SlotItem item;
      bool got_item = false;
      {
        std::unique_lock<std::mutex> lk(slot_mu);
        if (accum.empty()) {
          slot_cv.wait(lk, [&]() { return slot_stop || !slot_q.empty(); });
        } else {
          slot_cv.wait_until(lk, accum_start + std::chrono::milliseconds(15),
                             [&]() { return slot_stop || !slot_q.empty(); });
        }
        if (!slot_q.empty()) {
          item = std::move(slot_q.front());
          slot_q.pop_front();
          got_item = true;
        } else if (slot_stop) {
          break;
        }
      }
      if (got_item) {
        slot_cv.notify_all();
        if (!item.payload.empty()) {
          if (accum.empty())
            accum_start = std::chrono::steady_clock::now();
          for (uint32_t i = 0; i < item.valid_frames; ++i) {
            const uint8_t *frame = item.payload.data() + static_cast<size_t>(i) * GBUS_C2H_SLOT_FRAME_BYTES;
            if (!decoder.frame(frame, [&](const uint8_t *native) {
                  accum.insert(accum.end(), native, native + Z16Decoder::native_bytes);
                })) {
              fprintf(stderr, "[gbus-relay] Z16 decode failed at slot_seq=%u frame=%u\n", item.seq, i);
              flush_accum(true);
              push_wire(FRAME_EOF, EIO, {});
              goto cleanup_compressor;
            }
          }
          if (accum.size() >= slab_bytes)
            flush_accum(false);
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
  cleanup_compressor:
#ifndef NO_ZSTD_COMPRESSION
    if (cctx)
      ZSTD_freeCCtx(cctx);
#endif
    {
      std::lock_guard<std::mutex> lk(wire_mu);
      wire_stop = true;
    }
    wire_cv.notify_all();
  });

  // Stage 3: async TCP sender
  while (!interrupted && !stopping.load(std::memory_order_acquire)) {
    WireItem w;
    {
      std::unique_lock<std::mutex> lk(wire_mu);
      if (!wire_cv.wait_for(lk, std::chrono::milliseconds(50), [&]() { return wire_stop || !wire_q.empty(); })) {
        pollfd p{sock, POLLIN, 0};
        if (poll(&p, 1, 0) > 0)
          break;
        continue;
      }
      if (wire_stop && wire_q.empty()) {
        // Keep C2H socket open after clean ILA_TRIGGER stop so fork checkers
        // can finish draining before fpga-host closes the connection.
        lk.unlock();
        pollfd p{sock, POLLIN, 0};
        if (poll(&p, 1, 50) > 0)
          break;
        continue;
      }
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
  reader.join();
  compressor.join();
  shutdown(sock, SHUT_WR);

  const double elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - stream_t0).count();
  struct rusage ru {};
  getrusage(RUSAGE_SELF, &ru);
  const double u_s = ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6;
  const double s_s = ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
  const double z16_mb = total_z16_bytes.load() / 1e6;
  const double raw_mb = total_raw_bytes.load() / 1e6;
  const double wire_mb = total_wire_bytes.load() / 1e6;
  const double ratio = wire_mb > 0 ? raw_mb / wire_mb : 0.0;
  fprintf(stderr,
          "[gbus-relay] level=%d slab=%zu slots=%llu elapsed=%.2fs gbus_z16=%.2fMB (%.2fMB/s) "
          "dma_ms=%.0f consume_ms=%.0f | raw=%.2fMB tcp_wire=%.2fMB (%.2fMB/s) ratio=%.2fx | "
          "frames mask=%llu raw=%llu | cpu_u=%.2fs cpu_s=%.2fs\n",
          cfg.level, slab_pkts, static_cast<unsigned long long>(total_slots.load()), elapsed_s, z16_mb,
          elapsed_s > 0 ? z16_mb / elapsed_s : 0.0, total_dma_us.load() / 1000.0, total_consume_us.load() / 1000.0,
          raw_mb, wire_mb, elapsed_s > 0 ? wire_mb / elapsed_s : 0.0, ratio,
          static_cast<unsigned long long>(frames_mask.load()), static_cast<unsigned long long>(frames_raw.load()), u_s,
          s_s);
}

} // namespace

int main(int argc, char **argv) {
  const char *ip = nullptr, *token_path = nullptr;
  unsigned port = 0, timeout = 120;
  RelayConfig cfg;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--zstd") {
      cfg.compress = true;
      continue;
    }
    if (arg == "--no-zstd") {
      cfg.compress = false;
      continue;
    }
    if (arg == "--raw") {
      cfg.force_raw = true;
      continue;
    }
    if (arg == "--help") {
      puts("fpga-gbus-relay --connect IPv4 --port N --token-file PATH [--no-zstd] [--raw] "
           "[--level N] [--slab-pkts N] [--connect-timeout SECONDS] [--gbus-host HOST] [--board N] [--fpga N]");
      return 0;
    }
    if (++i == argc) {
      fprintf(stderr, "missing option value for %s\n", arg.c_str());
      return 2;
    }
    if (arg == "--connect") {
      ip = argv[i];
    } else if (arg == "--token-file") {
      token_path = argv[i];
    } else if (arg == "--gbus-host") {
      cfg.gbus_host = argv[i];
    } else {
      char *end = nullptr;
      unsigned long value = strtoul(argv[i], &end, 10);
      if (!end || *end)
        return 2;
      if (arg == "--port") {
        if (!value || value > 65535)
          return 2;
        port = static_cast<unsigned>(value);
      } else if (arg == "--connect-timeout") {
        if (!value || value > 65535)
          return 2;
        timeout = static_cast<unsigned>(value);
      } else if (arg == "--level") {
        if (!value || value > 19)
          return 2;
        cfg.level = static_cast<int>(value);
      } else if (arg == "--slab-pkts") {
        if (!value)
          return 2;
        cfg.slab_pkts = value;
      } else if (arg == "--board") {
        if (value > 255)
          return 2;
        cfg.board = static_cast<uint8_t>(value);
      } else if (arg == "--fpga") {
        if (value > 255)
          return 2;
        cfg.fpga = static_cast<uint8_t>(value);
      } else {
        fprintf(stderr, "unknown option: %s\n", arg.c_str());
        return 2;
      }
    }
  }

  struct sigaction sa {};
  sa.sa_handler = handle_sig;
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  signal(SIGPIPE, SIG_IGN);

  GbusContext gbus;
  gbus.board = cfg.board;
  gbus.fpga = cfg.fpga;

  int control = -1, c2h_sock = -1;
  std::atomic<bool> stopping{false};
  std::thread stream_thread;
  int result = 0;

  try {
    gbus.initialized = gbus_initialize(cfg.gbus_host.c_str());
    if (!gbus.initialized)
      throw std::runtime_error("gbus_initialize failed");
    if (!gbus.probe())
      throw std::runtime_error("GBus C2H probe failed");

    std::string token = token_file(token_path);
    sockaddr_in address = endpoint(ip, port);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout);

    control = connect_peer(address, deadline);
    tune_socket(control, true);
    require(authenticate(control, token, false), "relay authenticate control");

    uint32_t channels = 0, packet = 0;
    PacketLayout layout{};
    require(get(control, channels) && get(control, packet) && get(control, layout.packge_num) &&
                get(control, layout.batch_bytes) && get(control, layout.entry_bytes) && channels == 1 &&
                layout.valid() && packet == layout.packet_bytes() && layout.packge_num == GBUS_C2H_PACKGE_NUM &&
                layout.batch_bytes == GBUS_C2H_BATCH_BYTES && layout.entry_bytes == GBUS_C2H_ENTRY_BYTES,
            "gbus-relay requires channels=1 and GBS2 native layout (8x64B batch, 96B entry)");
    require(put(control, uint32_t(0)), "relay control status");

    c2h_sock = connect_peer(address, deadline);
    require(authenticate(c2h_sock, token, false), "relay authenticate stream");
    require(put(c2h_sock, uint32_t(0)) && put(c2h_sock, uint32_t(0)), "relay stream status");

    socket_timeout(control);
    socket_timeout(c2h_sock);

    stream_thread = std::thread([&]() {
      uint32_t start = 0;
      if (!get(c2h_sock, start) || start != STREAM_START) {
        fprintf(stderr, "[gbus-relay] unexpected stream handshake word %u\n", start);
        shutdown(c2h_sock, SHUT_RDWR);
        return;
      }
      run_c2h_stream(c2h_sock, gbus, layout, cfg, stopping);
    });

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
        uint32_t status = 0;
        if (op == WRITE32) {
          if (addr_or_sz == HOST_IO_MEM_H2C_ADDR && value != 0)
            gbus.h2c_offset = 0;
          if (addr_or_sz == HOST_IO_ILA_TRIGGER_ADDR && value != 0) {
            // Prevent the reader from preposting another blocking slot read
            // while still forwarding the hardware trigger write for external ILA.
            gbus.c2h_stop.store(true, std::memory_order_release);
          }
          if (!gbus.reg_write(addr_or_sz, value))
            status = EIO;
          if (!status && addr_or_sz == HOST_IO_CFG_RESET_ADDR && (value & 1U))
            usleep(1000);
        } else {
          if (!gbus.reg_read(addr_or_sz, value))
            status = EIO;
        }
        if (!put(control, status) || (op == READ32 && !put(control, value)))
          break;
      } else if (op == H2C) {
        require(addr_or_sz > 0 && addr_or_sz <= MAX_BLOCK, "relay H2C frame limit");
        std::vector<uint8_t> buf(addr_or_sz);
        if (!io(control, buf.data(), addr_or_sz, false))
          break;
        const bool ok = gbus.h2c_write(buf.data(), addr_or_sz);
        const uint32_t status = ok ? 0U : static_cast<uint32_t>(EIO);
        const uint32_t written = ok ? addr_or_sz : 0U;
        if (!put(control, status) || !put(control, written))
          break;
      } else {
        errno = EPROTO;
        require(false, "relay unknown command");
      }
    }
  } catch (const std::exception &e) {
    fprintf(stderr, "[gbus-relay] error: %s\n", e.what());
    result = 1;
  }

  stopping.store(true, std::memory_order_release);
  gbus.c2h_stop.store(true, std::memory_order_release);
  if (control >= 0) {
    shutdown(control, SHUT_RDWR);
    close(control);
  }
  if (c2h_sock >= 0)
    shutdown(c2h_sock, SHUT_RDWR);
  if (stream_thread.joinable())
    stream_thread.join();
  if (c2h_sock >= 0)
    close(c2h_sock);
  if (gbus.initialized) {
    gbus_finalize();
    gbus.initialized = false;
  }
  return result;
}
