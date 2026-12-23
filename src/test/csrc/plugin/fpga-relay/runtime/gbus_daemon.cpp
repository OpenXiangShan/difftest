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
// UVHS GBus-backed relay daemon speaking the fpga-relay framed wire protocol.
// Runs locally on the UVHS runtime machine against libuvgbus.so (127.0.0.1),
// decodes Z16 dual-slot C2H frames into native FpgaPackgeHead packets,
// compresses slabs with MASK-COL + ZSTD, and streams over TCP to standard
// fpga-host (FpgaRelayClient) with zero libuvgbus.so dependency on compute hosts.

#include "daemon.h"
#include "uvaps_gbus_runtime.h"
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
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace fpga_relay;

namespace {

// Fixed UVHS GeneralBus / GeneralBD endpoint topology.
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
constexpr uint32_t HOST_IO_MEM_INIT_ADDR = 0x20U;
constexpr uint32_t HOST_IO_MEM_H2C_ADDR = 0x28U;
constexpr uint32_t HOST_IO_ILA_SIZE_ADDR = 0x3cU;

static_assert(GBUS_C2H_PACKGE_NUM * GBUS_C2H_ENTRY_BYTES == Z16Decoder::native_bytes);
static_assert(GBUS_C2H_SLOT_READ_BYTES % 32 == 0);
static_assert(GBUS_H2C_CHUNK_BYTES % 32 == 0 && GBUS_H2C_CHUNK_BYTES <= 0x7ffe0ULL);
static_assert(GBUS_C2H_SLOT_APERTURE % GBUS_H2C_CHUNK_BYTES == 0);

enum class SlotDmaStatus {
  Ok,
  Cancelled,
  SdkError,
  FileError
};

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

bool all_zero(const uint8_t *first, const uint8_t *last) {
  return std::all_of(first, last, [](uint8_t b) { return b == 0; });
}

bool validate_slot_frames(const uint8_t *slot_data, uint32_t expected_seq, uint32_t valid_frames, uint8_t &frame_seq) {
  for (uint32_t i = 0; i < valid_frames; ++i) {
    const uint8_t *frame = slot_data + GBUS_C2H_SLOT_HEADER_BYTES + static_cast<size_t>(i) * GBUS_C2H_SLOT_FRAME_BYTES;
    if (!Z16Decoder::validate_header(frame, frame_seq)) {
      const unsigned words = static_cast<unsigned>(frame[1]) | (static_cast<unsigned>(frame[2]) << 8);
      fprintf(stderr, "[gbus-relay] invalid Z16 frame slot_seq=%u frame=%u seq=%u (expected %u) unit=%u words=%u\n",
              expected_seq, i, frame[0], frame_seq, frame[3], words);
      return false;
    }
    ++frame_seq;
  }
  return true;
}

struct RelayConfig {
  CommonOptions common;
  uint8_t board = 0;
  uint8_t fpga = 2;
  std::string gbus_host = "127.0.0.1";

  RelayConfig() {
    common.level = 1;
    common.slab_pkts = 1920; // 2 GBus slots
  }
};

struct GbusContext {
  std::recursive_mutex mu;
  uint8_t board = 0;
  uint8_t fpga = 2;
  bool initialized = false;
  std::atomic<bool> c2h_stop{false};
  uint64_t h2c_offset = 0;

  bool reg_read(uint64_t offset, uint32_t &out) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    std::vector<uint8_t> data;
    const int rc =
        gbus_read(GBUS_PROTOTYPING_INSTANCE, board, fpga, GBUS_CONFIG_INSTANCE, GBUS_CONFIG_BASE + offset, 1, data);
    if (rc != 1 || data.size() != 4)
      return false;
    out = get_le32(data.data());
    return true;
  }

  bool reg_write(uint64_t offset, uint32_t value) {
    std::lock_guard<std::recursive_mutex> lk(mu);
    std::vector<uint8_t> data(4);
    put_le32(data.data(), value);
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

  SlotDmaStatus dma_read_file(uint64_t offset, uint32_t bytes, const std::string &path, std::vector<uint8_t> &out,
                              const std::atomic<bool> &stopping) {
    ::unlink(path.c_str());
    int rc;
    {
      std::lock_guard<std::recursive_mutex> lk(mu);
      if (c2h_stop.load(std::memory_order_acquire) || stopping.load(std::memory_order_acquire) || interrupted)
        return SlotDmaStatus::Cancelled;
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
      if (c2h_stop.load(std::memory_order_acquire) || stopping.load(std::memory_order_acquire) || interrupted) {
        ::close(fd);
        ::unlink(path.c_str());
        return SlotDmaStatus::Cancelled;
      }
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
    for (size_t off = 0; off < size;) {
      const uint64_t wire_offset = h2c_offset % GBUS_C2H_SLOT_APERTURE;
      const size_t chunk = std::min<size_t>(
          {GBUS_H2C_CHUNK_BYTES, size - off, static_cast<size_t>(GBUS_C2H_SLOT_APERTURE - wire_offset)});
      std::vector<uint8_t> data(buf + off, buf + off + chunk);
      if (gbus_dma_write(GBUS_PROTOTYPING_INSTANCE, board, fpga, GBUS_DDR_INSTANCE, wire_offset, chunk, GBUS_CHANNEL,
                         GBUS_PORT, data) != 1) {
        return false;
      }
      off += chunk;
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

void run_c2h_stream(int sock, GbusContext &gbus, const PacketLayout &layout, const RelayConfig &cfg,
                    std::atomic<bool> &stopping, std::atomic<uint32_t> &stream_status) {
  tune_socket(sock, false);
  const size_t packet = layout.packet_bytes();
  const size_t max_slab_pkts = std::max<size_t>(1, MAX_BLOCK / packet);
  const size_t slab_pkts = std::max<size_t>(1, std::min<size_t>(cfg.common.slab_pkts, max_slab_pkts));
  const size_t slab_bytes = slab_pkts * packet;

  struct SlotItem {
    uint32_t seq = 0;
    uint32_t valid_frames = 0;
    std::vector<uint8_t> payload; // valid_frames * GBUS_C2H_SLOT_FRAME_BYTES
    uint32_t error = 0;
    bool eof = false;
  };

  constexpr size_t MAX_SLOT_Q = 64;

  std::mutex slot_mu;
  std::condition_variable slot_cv;
  std::deque<SlotItem> slot_q;
  WireQueue wire_q;
  bool slot_stop = false;

  auto request_stop = [&]() {
    gbus.c2h_stop.store(true, std::memory_order_release);
    {
      std::lock_guard<std::mutex> lk(slot_mu);
      slot_stop = true;
    }
    slot_cv.notify_all();
    wire_q.request_stop();
  };

  std::atomic<uint64_t> total_slots{0}, total_z16_bytes{0}, total_dma_us{0}, total_consume_us{0};
  EncoderStats stats;
  const auto stream_t0 = std::chrono::steady_clock::now();

  // Stage 1: local GBus dual-slot DMA reader
  std::thread reader([&]() {
    const std::string dma_dir = create_dma_dir();
    if (dma_dir.empty()) {
      fprintf(stderr, "[gbus-relay] failed to create temporary DMA directory\n");
      stream_status.store(EIO, std::memory_order_release);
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
      stream_status.store(EIO, std::memory_order_release);
      std::lock_guard<std::mutex> lk(slot_mu);
      slot_q.push_back(SlotItem{0, 0, {}, EIO, true});
      slot_cv.notify_all();
      return;
    }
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
      if (is_eof) {
        terminal_error = true;
        if (err != 0)
          stream_status.store(err, std::memory_order_release);
      }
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
        const SlotDmaStatus dma_status = gbus.dma_read_file(offset, GBUS_C2H_SLOT_READ_BYTES, dma_path, slot, stopping);
        total_dma_us.fetch_add(monotonic_us() - t_dma, std::memory_order_relaxed);
        if (dma_status == SlotDmaStatus::Cancelled)
          break;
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
              (diag_status & (GBUS_C2H_STATUS_FRAME_ERROR | GBUS_C2H_STATUS_PROTOCOL_ERROR)) || diag_next != expected ||
              (expected > 0 && !(diag_status & GBUS_C2H_STATUS_ENABLED))) {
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
        if (!stopping.load(std::memory_order_acquire) && !interrupted) {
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
          !(diag_status & GBUS_C2H_STATUS_PRESENT) || !(diag_status & GBUS_C2H_STATUS_ENABLED) ||
          (diag_status & (GBUS_C2H_STATUS_FRAME_ERROR | GBUS_C2H_STATUS_PROTOCOL_ERROR)) || diag_next != expected) {
        fprintf(stderr, "[gbus-relay] final CONSUME verification failed expected=%u status=0x%08x next=%u prod=%u\n",
                expected, diag_status, diag_next, diag_prod);
        push_slot_error(EIO, true);
      }
    }

  cleanup_reader:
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
    SlabAccumulator accum(packet, slab_bytes, slab_bytes + static_cast<size_t>(GBUS_C2H_SLOT_FRAMES) * packet, layout,
                          cfg.common.level, wire_q, stats);
    Z16Decoder decoder;

    while (true) {
      SlotItem item;
      bool got_item = false;
      {
        std::unique_lock<std::mutex> lk(slot_mu);
        if (accum.empty()) {
          slot_cv.wait(lk, [&]() { return slot_stop || !slot_q.empty(); });
        } else {
          slot_cv.wait_until(lk, accum.start_time() + IDLE_FLUSH_INTERVAL,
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
          for (uint32_t i = 0; i < item.valid_frames; ++i) {
            const uint8_t *frame = item.payload.data() + static_cast<size_t>(i) * GBUS_C2H_SLOT_FRAME_BYTES;
            if (!decoder.decode_validated_frame(
                    frame, [&](const uint8_t *native) { accum.append(native, Z16Decoder::native_bytes); })) {
              fprintf(stderr, "[gbus-relay] Z16 decode failed at slot_seq=%u frame=%u\n", item.seq, i);
              stream_status.store(EIO, std::memory_order_release);
              accum.flush(true);
              wire_q.push(FRAME_EOF, EIO, {});
              goto cleanup_compressor;
            }
          }
          if (accum.size() >= slab_bytes)
            accum.flush(false);
        }
        if (item.error || item.eof) {
          accum.flush(true);
          wire_q.push(FRAME_EOF, item.error, {});
          if (item.eof)
            break;
        }
      } else if (!accum.empty() && std::chrono::steady_clock::now() - accum.start_time() >= IDLE_FLUSH_INTERVAL) {
        accum.flush(true);
      }
    }
    accum.flush(true);
  cleanup_compressor:
    wire_q.request_stop();
  });

  // Stage 3: async TCP sender
  run_wire_sender(sock, wire_q, interrupted, stopping);

  request_stop();
  reader.join();
  compressor.join();
  shutdown(sock, SHUT_WR);

  const double elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - stream_t0).count();
  double u_s = 0.0, s_s = 0.0;
  get_process_cpu_times(u_s, s_s);
  const double z16_mb = total_z16_bytes.load() / 1e6;
  const double raw_mb = stats.total_raw_bytes.load() / 1e6;
  const double wire_mb = stats.total_wire_bytes.load() / 1e6;
  const double ratio = wire_mb > 0 ? raw_mb / wire_mb : 0.0;
  fprintf(stderr,
          "[gbus-relay] level=%d slab=%zu slots=%llu elapsed=%.2fs gbus_z16=%.2fMB (%.2fMB/s) "
          "dma_ms=%.0f consume_ms=%.0f | raw=%.2fMB tcp_wire=%.2fMB (%.2fMB/s) ratio=%.2fx | "
          "frames mask=%llu raw=%llu | cpu_u=%.2fs cpu_s=%.2fs\n",
          cfg.common.level, slab_pkts, static_cast<unsigned long long>(total_slots.load()), elapsed_s, z16_mb,
          elapsed_s > 0 ? z16_mb / elapsed_s : 0.0, total_dma_us.load() / 1000.0, total_consume_us.load() / 1000.0,
          raw_mb, wire_mb, elapsed_s > 0 ? wire_mb / elapsed_s : 0.0, ratio,
          static_cast<unsigned long long>(stats.frames_mask.load()),
          static_cast<unsigned long long>(stats.frames_raw.load()), u_s, s_s);
}

} // namespace

int main(int argc, char **argv) {
  RelayConfig cfg;
  for (int i = 1; i < argc; ++i) {
    std::string arg = argv[i];
    if (arg == "--help") {
      puts(
          "fpga-gbus-relay --connect IPv4 --port N --token-file PATH "
          "[--level N] [--slab-pkts N] [--connect-timeout SECONDS] [--gbus-host HOST] [--board N] [--fpga N]");
      return 0;
    }
    if (++i == argc) {
      fprintf(stderr, "missing option value for %s\n", arg.c_str());
      return 2;
    }
    const ArgStatus st = parse_common_value(arg, argv[i], cfg.common);
    if (st == ArgStatus::Handled)
      continue;
    if (st == ArgStatus::Error)
      return 2;
    if (arg == "--gbus-host") {
      cfg.gbus_host = argv[i];
    } else if (arg == "--board" || arg == "--fpga") {
      unsigned long value = 0;
      const unsigned long max_val = (arg == "--fpga") ? 3 : 255;
      if (!parse_ulong(argv[i], value, 0, max_val))
        return 2;
      if (arg == "--board")
        cfg.board = static_cast<uint8_t>(value);
      else
        cfg.fpga = static_cast<uint8_t>(value);
    } else {
      fprintf(stderr, "unknown option: %s\n", arg.c_str());
      return 2;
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
  std::atomic<uint32_t> stream_status{0};
  std::thread stream_thread;
  int result = 0;

  try {
    gbus.initialized = gbus_initialize(cfg.gbus_host.c_str());
    if (!gbus.initialized)
      throw std::runtime_error("gbus_initialize failed");
    if (!gbus.probe())
      throw std::runtime_error("GBus C2H probe failed");

    std::string token = token_file(cfg.common.token_path);
    sockaddr_in address = endpoint(cfg.common.ip, cfg.common.port);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(cfg.common.timeout);

    control = connect_peer(address, deadline, interrupted);
    tune_socket(control, true);
    require(authenticate(control, token, false), "relay authenticate control");

    uint32_t channels = 0;
    PacketLayout layout{};
    require(read_control_profile(control, channels, layout) && channels == 1 &&
                layout.packge_num == GBUS_C2H_PACKGE_NUM && layout.batch_bytes == GBUS_C2H_BATCH_BYTES &&
                layout.entry_bytes == GBUS_C2H_ENTRY_BYTES,
            "gbus-relay requires channels=1 and GBS2 native layout (8x64B batch, 96B entry)");
    require(put(control, uint32_t(0)), "relay control status");

    c2h_sock = connect_peer(address, deadline, interrupted);
    require(authenticate(c2h_sock, token, false), "relay authenticate stream");
    require(put(c2h_sock, uint32_t(0)) && put(c2h_sock, uint32_t(0)), "relay stream status");

    socket_timeout(control);
    socket_timeout(c2h_sock);

    stream_thread = std::thread([&, layout]() {
      if (!wait_stream_start(c2h_sock, interrupted, gbus.c2h_stop, "[gbus-relay]"))
        return;
      run_c2h_stream(c2h_sock, gbus, layout, cfg, stopping, stream_status);
    });

    serve_control_rpc(
        control, interrupted,
        [&](uint32_t addr, uint32_t &value) -> uint32_t { return gbus.reg_read(addr, value) ? 0U : EIO; },
        [&](uint32_t addr, uint32_t value) -> uint32_t {
          if (addr == HOST_IO_MEM_H2C_ADDR && value != 0)
            gbus.h2c_offset = 0;
          if (!gbus.reg_write(addr, value))
            return EIO;
          if (addr <= HOST_IO_ILA_SIZE_ADDR) {
            // Allow SimTop's 10-cycle cfgReset pulse to finish before reading back.
            if (addr == HOST_IO_CFG_RESET_ADDR && (value & 1U))
              usleep(1000);
            // GeneralBD writes are posted and uvhs_generalbd_axilite_bridge drops
            // a back-to-back write while S_AW_W/S_B is active; a readback fences
            // completion because the bridge queues reads until B finishes.
            uint32_t observed = 0;
            if (!gbus.reg_read(addr, observed))
              return EIO;
            if (addr != HOST_IO_CFG_RESET_ADDR && addr != HOST_IO_MEM_INIT_ADDR && addr != HOST_IO_MEM_H2C_ADDR &&
                observed != value) {
              fprintf(stderr, "[gbus-relay] BAR write readback mismatch addr=0x%x wrote=0x%08x read=0x%08x\n", addr,
                      value, observed);
              return EIO;
            }
          }
          return 0;
        },
        [&](const void *buf, size_t size, size_t &written) -> uint32_t {
          const bool ok = gbus.h2c_write(static_cast<const uint8_t *>(buf), size);
          written = ok ? size : 0U;
          return ok ? 0U : static_cast<uint32_t>(EIO);
        },
        [&]() -> uint32_t {
          // Stop C2H and wait for the reader's final CONSUME/diagnostics check
          // before the host clears HOST_IO_LINK_ENABLE in RTL.
          gbus.c2h_stop.store(true, std::memory_order_release);
          if (c2h_sock >= 0)
            shutdown(c2h_sock, SHUT_RDWR);
          if (stream_thread.joinable())
            stream_thread.join();
          return stream_status.load(std::memory_order_acquire);
        });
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
