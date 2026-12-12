// clang-format off
#include "gbus_transport.h"
#include <cstring> // Generated difftest-dpic.h / difftest-delta.h use memset/memcpy without including <cstring>.
#include "difftest-dpic.h"
// clang-format on
#include "xdma.h"
#include "z16_decode.h"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <unistd.h>
#include <uvaps_gbus_runtime.h>
#include <vector>

// Standalone transport tests may use a stub difftest header that omits this
// FPGA Batch declaration; production FPGA builds get the same symbol from the
// generated header.
extern "C" void v_difftest_Batch(uint8_t io[CONFIG_DIFFTEST_BATCH_BYTELEN]);

namespace {
thread_local const GbusTransport *g_dispatch_owner = nullptr;

struct DispatchWorkerScope {
  const GbusTransport *prev;
  explicit DispatchWorkerScope(const GbusTransport *owner) : prev(g_dispatch_owner) {
    g_dispatch_owner = owner;
  }
  ~DispatchWorkerScope() {
    g_dispatch_owner = prev;
  }
};

// Fixed UVHS GeneralBus / GeneralBD endpoint topology.
constexpr uint8_t GBUS_PROTOTYPING_INSTANCE = 0;
constexpr uint8_t GBUS_CONFIG_INSTANCE = 0;
constexpr uint8_t GBUS_DDR_INSTANCE = 0;
constexpr uint8_t GBUS_CHANNEL = 0;
constexpr uint8_t GBUS_PORT = 0;
constexpr uint64_t GBUS_CONFIG_BASE = 0x1000ULL;

// Fixed H2C / C2H receiver defaults.
constexpr uint64_t GBUS_H2C_CHUNK_BYTES = 262144ULL; // 256 KiB (<= 0x7ffe0 SDK/AXI cap)
constexpr size_t GBUS_C2H_DISPATCH_QUEUE_LIMIT = 4;
constexpr uint32_t GBUS_C2H_IDLE_TIMEOUT_SEC = 30;
constexpr uint32_t GBUS_C2H_POLL_US = 100;
constexpr uint32_t GBUS_C2H_SLOT_READ_RETRIES = 2;

// Dual-slot C2H GeneralBD local register offsets (relative to GBUS_CONFIG_BASE = 0x1000).
constexpr uint64_t GBUS_REG_C2H_STATUS = 0x1200;
constexpr uint64_t GBUS_REG_C2H_CTRL = 0x1204;
constexpr uint64_t GBUS_REG_C2H_ID = 0x1208;
constexpr uint64_t GBUS_REG_C2H_GEOMETRY = 0x120c;
// Read: published-unreturned slots (0..2); Write: return sequence number.
constexpr uint64_t GBUS_REG_C2H_AVAILABLE = 0x123c;
constexpr uint64_t GBUS_REG_C2H_SLOT_NEXT_SEQ = 0x1250;
constexpr uint64_t GBUS_REG_C2H_SLOT_PROD_SEQ = 0x1254;

constexpr uint32_t GBUS_C2H_SLOT_ID_MAGIC = 0x47425332u;   // Dual-slot C2H endpoint ID
constexpr uint32_t GBUS_C2H_SLOT_HEADER_TAG = 0x534c5431u; // ASCII "SLT1"
constexpr uint64_t GBUS_C2H_SLOT_APERTURE = 0x0fb00000ULL;
constexpr uint32_t GBUS_C2H_SLOT_STRIDE = 0x00080000u;
constexpr uint32_t GBUS_C2H_SLOT_FRAMES = 960;
constexpr uint32_t GBUS_C2H_SLOT_FRAME_BYTES = 544;
constexpr uint32_t GBUS_C2H_SLOT_HEADER_BYTES = 32;
constexpr uint32_t GBUS_C2H_SLOT_READ_BYTES =
    GBUS_C2H_SLOT_HEADER_BYTES + GBUS_C2H_SLOT_FRAMES * GBUS_C2H_SLOT_FRAME_BYTES;
constexpr uint32_t GBUS_C2H_EXPECTED_GEOMETRY = (GBUS_C2H_SLOT_FRAMES << 16) | GBUS_C2H_SLOT_FRAME_BYTES;
constexpr uint32_t GBUS_C2H_BATCH_BYTES = 64;

static_assert(GBUS_C2H_SLOT_FRAME_BYTES == Z16Decoder::wire_bytes);
static_assert(GBUS_C2H_SLOT_READ_BYTES == 522272);
static_assert(GBUS_C2H_SLOT_READ_BYTES % 32 == 0);
static_assert(GBUS_H2C_CHUNK_BYTES % 32 == 0 && GBUS_H2C_CHUNK_BYTES <= 0x7ffe0ULL);
static_assert(GBUS_C2H_SLOT_APERTURE % GBUS_H2C_CHUNK_BYTES == 0);
static_assert(sizeof(FpgaPackgeHead) == Z16Decoder::native_bytes);

constexpr uint32_t GBUS_C2H_STATUS_PRESENT = 1U << 31;
constexpr uint32_t GBUS_C2H_STATUS_FRAME_ERROR = 1U << 30;
constexpr uint32_t GBUS_C2H_STATUS_PROTOCOL_ERROR = 1U << 29;
constexpr uint32_t GBUS_C2H_STATUS_ENABLED = 1U << 7;

constexpr uint32_t GBUS_C2H_CTRL_ENABLE = 1U << 0;
constexpr uint32_t GBUS_C2H_CTRL_ARMED = 1U << 1;

inline bool signal_interrupted() {
  return __atomic_load_n(&signal_num, __ATOMIC_RELAXED) != 0;
}

uint64_t monotonic_us() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

uint64_t env_u64(const char *name, uint64_t fallback, uint64_t maximum) {
  const char *v = std::getenv(name);
  if (!v)
    return fallback;
  char *end = nullptr;
  errno = 0;
  unsigned long long parsed = std::strtoull(v, &end, 0);
  if (errno || end == v || *end || *v < '0' || *v > '9' || parsed > maximum) {
    std::fprintf(stderr, "[fpga-host] invalid %s=%s\n", name, v);
    std::exit(EXIT_FAILURE);
  }
  return static_cast<uint64_t>(parsed);
}

uint32_t load_le32_at(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

uint32_t load_le32(const std::vector<uint8_t> &v) {
  return v.size() < 4 ? 0U : load_le32_at(v.data());
}

bool all_zero(const uint8_t *first, const uint8_t *last) {
  return std::all_of(first, last, [](uint8_t byte) { return byte == 0; });
}

std::vector<uint8_t> store_le32(uint32_t value) {
  return {static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value >> 16),
          static_cast<uint8_t>(value >> 24)};
}

enum class SlotHeaderCheck {
  Valid,
  AllZeroReset,
  Invalid,
};

SlotHeaderCheck parse_slot_header(const uint8_t *header, uint32_t expected_seq, uint32_t &valid_frames, uint32_t &tag,
                                  uint32_t &header_seq, bool &zero_tail) {
  tag = load_le32_at(header);
  header_seq = load_le32_at(header + 4);
  valid_frames = load_le32_at(header + 8);
  zero_tail = all_zero(header + 12, header + GBUS_C2H_SLOT_HEADER_BYTES);
  if (tag == GBUS_C2H_SLOT_HEADER_TAG && header_seq == expected_seq && valid_frames >= 1 &&
      valid_frames <= GBUS_C2H_SLOT_FRAMES && zero_tail)
    return SlotHeaderCheck::Valid;
  if (all_zero(header, header + GBUS_C2H_SLOT_HEADER_BYTES))
    return SlotHeaderCheck::AllZeroReset;
  return SlotHeaderCheck::Invalid;
}
} // namespace

GbusTransport::GbusTransport() {
  board_ = static_cast<uint8_t>(env_u64("GBUS_BOARD", 0, 255));
  // On the default UVHS partition, B0.F2 hosts U_GBUS_HOST (fpga=2).
  fpga_ = static_cast<uint8_t>(env_u64("GBUS_FPGA", 2, 255));
  timing_ = env_u64("GBUS_TIMING", 0, 1) != 0;

  const char *host = std::getenv("GBUS_HOST");
  host_ = host && *host ? host : "localhost";
  initialized_ = gbus_initialize(host_.c_str());
  if (!initialized_) {
    std::fprintf(stderr, "[fpga-host] GBus initialize failed (host=%s)\n", host_.c_str());
    std::exit(EXIT_FAILURE);
  }
  std::fprintf(stderr, "[fpga-host] GBus initialized host=%s board=%u fpga=%u\n", host_.c_str(), board_, fpga_);
  // Validate the dual-slot C2H endpoint before touching BAR/H2C.
  c2h_probe();
}

GbusTransport::~GbusTransport() {
  stop();
  c2h_finish_dispatch();
  c2h_slot_cleanup_dma_file();
  if (initialized_) {
    if (!gbus_finalize()) {
      std::fprintf(stderr, "[fpga-host] GBus finalize failed; socket close unconfirmed\n");
    } else {
      std::fprintf(stderr, "[fpga-host] GBus finalized; socket close confirmed\n");
    }
    initialized_ = false;
  }
}

bool GbusTransport::on_dispatch_thread() const {
  return g_dispatch_owner == this;
}

void GbusTransport::record_async_failure(const char *message) {
  {
    std::lock_guard<std::mutex> lock(fatal_error_mutex_);
    if (fatal_error_.empty() && message && *message)
      fatal_error_ = message;
  }
  c2h_slot_failed_.store(true, std::memory_order_release);
  stop();
}

void GbusTransport::fail_io_or_exit(const char *message) {
  if (on_dispatch_thread()) {
    std::fprintf(stderr, "[fpga-host] %s (stopping dispatch worker for clean teardown)\n", message);
    record_async_failure(message);
    return;
  }
  fail_and_exit(message);
}

void GbusTransport::fail_and_exit(const char *message) {
  std::fprintf(stderr, "[fpga-host] %s\n", message);
  stop();
  c2h_finish_dispatch();
  c2h_slot_cleanup_dma_file();
  if (initialized_) {
    if (!gbus_finalize())
      std::fprintf(stderr, "[fpga-host] GBus finalize failed during error shutdown\n");
    initialized_ = false;
  }
  std::exit(EXIT_FAILURE);
}

void GbusTransport::start(bool enable_diff) {
  running_.store(true, std::memory_order_release);
  if (!enable_diff) {
    while (running_.load(std::memory_order_acquire) && !signal_interrupted())
      usleep(10000);
    return;
  }
  c2h_drain_slots();
}

void GbusTransport::stop() {
  running_.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(c2h_dispatch_mutex_);
    c2h_dispatch_cv_.notify_all();
  }
}

// ---------------------------------------------------------------- register I/O

bool GbusTransport::try_reg_read(uint64_t offset, uint32_t &out) {
  std::lock_guard<std::recursive_mutex> lock(runtime_mutex_);
  std::vector<uint8_t> data;
  const uint64_t begin = monotonic_us();
  const int rc =
      gbus_read(GBUS_PROTOTYPING_INSTANCE, board_, fpga_, GBUS_CONFIG_INSTANCE, GBUS_CONFIG_BASE + offset, 1, data);
  ++c2h_reg_calls_;
  c2h_reg_us_ += monotonic_us() - begin;
  if (rc != 1 || data.size() != 4) {
    dprintf(STDERR_FILENO,
            "[fpga-host] GBus C2H register read failed rc=%d offset=0x%llx size=4 actual=%zu begin=%llu end=%llu\n", rc,
            static_cast<unsigned long long>(GBUS_CONFIG_BASE + offset), data.size(),
            static_cast<unsigned long long>(begin), static_cast<unsigned long long>(monotonic_us()));
    return false;
  }
  out = load_le32(data);
  return true;
}

bool GbusTransport::try_reg_write(uint64_t offset, uint32_t value) {
  std::lock_guard<std::recursive_mutex> lock(runtime_mutex_);
  auto data = store_le32(value);
  const uint64_t begin = monotonic_us();
  const int rc =
      gbus_write(GBUS_PROTOTYPING_INSTANCE, board_, fpga_, GBUS_CONFIG_INSTANCE, GBUS_CONFIG_BASE + offset, 1, data);
  ++c2h_write_calls_;
  c2h_write_us_ += monotonic_us() - begin;
  if (rc != 1) {
    dprintf(STDERR_FILENO,
            "[fpga-host] GBus C2H register write failed rc=%d offset=0x%llx size=4 value=0x%x begin=%llu end=%llu\n",
            rc, static_cast<unsigned long long>(GBUS_CONFIG_BASE + offset), value,
            static_cast<unsigned long long>(begin), static_cast<unsigned long long>(monotonic_us()));
    return false;
  }
  return true;
}

uint32_t GbusTransport::c2h_reg_read(uint64_t offset) {
  uint32_t value = 0;
  if (!try_reg_read(offset, value))
    fail_and_exit("GBus C2H register read failed");
  return value;
}

// ------------------------------------------------------------------ C2H probe

void GbusTransport::c2h_probe() {
  if (CONFIG_DIFFTEST_BATCH_BYTELEN != GBUS_C2H_BATCH_BYTES)
    fail_and_exit("GBus C2H requires a 64-byte DiffTest Batch payload");

  const uint32_t id = c2h_reg_read(GBUS_REG_C2H_ID);
  if (id != GBUS_C2H_SLOT_ID_MAGIC) {
    char message[128];
    std::snprintf(message, sizeof(message), "GBus C2H endpoint id mismatch: got 0x%08x, expected 0x%08x", id,
                  GBUS_C2H_SLOT_ID_MAGIC);
    fail_and_exit(message);
  }
  const uint32_t geometry = c2h_reg_read(GBUS_REG_C2H_GEOMETRY);
  if (geometry != GBUS_C2H_EXPECTED_GEOMETRY) {
    char message[160];
    std::snprintf(message, sizeof(message),
                  "GBus C2H geometry mismatch: got 0x%08x (slot_frames=%u frame_bytes=%u), expected 0x%08x", geometry,
                  geometry >> 16, geometry & 0xffffU, GBUS_C2H_EXPECTED_GEOMETRY);
    fail_and_exit(message);
  }
  std::fprintf(stderr, "[fpga-host] GBus dual-slot C2H ready (id=0x%08x frames=%u frame_bytes=%u slot_bytes=%u)\n", id,
               GBUS_C2H_SLOT_FRAMES, GBUS_C2H_SLOT_FRAME_BYTES, GBUS_C2H_SLOT_READ_BYTES);
}

// ------------------------------------------------------------------ C2H slots

void GbusTransport::c2h_slot_cleanup_dma_file() {
  if (!c2h_slot_dma_path_.empty()) {
    ::unlink(c2h_slot_dma_path_.c_str());
    c2h_slot_dma_path_.clear();
  }
  if (!c2h_slot_dma_dir_.empty()) {
    ::rmdir(c2h_slot_dma_dir_.c_str());
    c2h_slot_dma_dir_.clear();
  }
}

// Every slot is one 522,272-byte burst.  Use the vendor SDK's synchronous file
// read into a private mkdtemp() directory (preferring tmpfs when TMPDIR is
// unset) so large bursts avoid vector staging limits without shared-tmp races.
GbusSlotDmaStatus GbusTransport::c2h_slot_dma_read(uint64_t offset, uint32_t bytes, std::vector<uint8_t> &out) {
  if (c2h_slot_dma_path_.empty()) {
    std::vector<std::string> dirs;
    const char *tmp = std::getenv("TMPDIR");
    if (tmp && *tmp)
      dirs.emplace_back(tmp);
    for (const char *fallback: {"/dev/shm", "/tmp", "."}) {
      if (std::find(dirs.begin(), dirs.end(), fallback) == dirs.end())
        dirs.emplace_back(fallback);
    }
    bool created = false;
    for (const auto &dir: dirs) {
      std::string tmpl = dir + "/gbus-slot-XXXXXX";
      std::vector<char> buf(tmpl.begin(), tmpl.end());
      buf.push_back('\0');
      if (::mkdtemp(buf.data()) == nullptr)
        continue;
      c2h_slot_dma_dir_.assign(buf.data());
      c2h_slot_dma_path_ = c2h_slot_dma_dir_ + "/slot.bin";
      created = true;
      break;
    }
    if (!created) {
      std::fprintf(stderr, "[fpga-host] GBus cannot create a private DMA dir in TMPDIR, /dev/shm, /tmp or .: %s\n",
                   std::strerror(errno));
      return GbusSlotDmaStatus::CreateError;
    }
  } else {
    // Always start from a missing file so a failed/short SDK write cannot be
    // mistaken for a fresh slot.
    ::unlink(c2h_slot_dma_path_.c_str());
  }

  int rc;
  {
    std::lock_guard<std::recursive_mutex> lock(runtime_mutex_);
    rc = gbus_dma_read(GBUS_PROTOTYPING_INSTANCE, board_, fpga_, GBUS_DDR_INSTANCE, offset, bytes, GBUS_CHANNEL,
                       GBUS_PORT, c2h_slot_dma_path_, 0);
  }
  if (rc != 1)
    return GbusSlotDmaStatus::SdkError;

  const int fd = ::open(c2h_slot_dma_path_.c_str(), O_RDONLY);
  if (fd < 0) {
    std::fprintf(stderr, "[fpga-host] GBus cannot open DMA result %s: %s\n", c2h_slot_dma_path_.c_str(),
                 std::strerror(errno));
    return GbusSlotDmaStatus::FileOpenError;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0 || st.st_size < static_cast<off_t>(bytes)) {
    std::fprintf(stderr, "[fpga-host] GBus DMA result %s is short: size=%lld expected=%u\n", c2h_slot_dma_path_.c_str(),
                 static_cast<long long>(st.st_size), bytes);
    ::close(fd);
    ::unlink(c2h_slot_dma_path_.c_str());
    return GbusSlotDmaStatus::ShortFile;
  }
  out.resize(bytes);
  size_t got = 0;
  while (got < bytes) {
    const ssize_t n = ::pread(fd, out.data() + got, bytes - got, static_cast<off_t>(got));
    if (n < 0 && errno == EINTR) {
      if (signal_interrupted()) {
        ::close(fd);
        ::unlink(c2h_slot_dma_path_.c_str());
        return GbusSlotDmaStatus::ReadError;
      }
      continue;
    }
    if (n <= 0) {
      std::fprintf(stderr, "[fpga-host] GBus short read from DMA result at %zu/%u: %s\n", got, bytes,
                   n < 0 ? std::strerror(errno) : "EOF");
      ::close(fd);
      ::unlink(c2h_slot_dma_path_.c_str());
      return GbusSlotDmaStatus::ReadError;
    }
    got += static_cast<size_t>(n);
  }
  ::close(fd);
  ::unlink(c2h_slot_dma_path_.c_str());
  return GbusSlotDmaStatus::Ok;
}

bool GbusTransport::c2h_slot_diagnostics(uint32_t &status, uint32_t &pending, uint32_t &next_seq, uint32_t &prod_seq) {
  return try_reg_read(GBUS_REG_C2H_STATUS, status) && try_reg_read(GBUS_REG_C2H_AVAILABLE, pending) &&
         try_reg_read(GBUS_REG_C2H_SLOT_NEXT_SEQ, next_seq) && try_reg_read(GBUS_REG_C2H_SLOT_PROD_SEQ, prod_seq);
}

bool GbusTransport::c2h_arm_slot_capture(unsigned &attempts, uint32_t &ctrl, uint32_t &status) {
  using Clock = std::chrono::steady_clock;
  const auto deadline = Clock::now() + std::chrono::seconds(1);
  attempts = 0;
  ctrl = 0;
  status = 0;
  while (running_.load(std::memory_order_acquire) && !signal_interrupted()) {
    if (!try_reg_write(GBUS_REG_C2H_CTRL, GBUS_C2H_CTRL_ENABLE))
      return false;
    ++attempts;
    if (!try_reg_read(GBUS_REG_C2H_CTRL, ctrl))
      return false;
    if (ctrl & GBUS_C2H_CTRL_ARMED)
      return true;
    if (Clock::now() >= deadline)
      break;
    usleep(1000);
  }
  (void)try_reg_read(GBUS_REG_C2H_STATUS, status);
  return false;
}

bool GbusTransport::c2h_validate_slot_frames(const uint8_t *slot_data, uint32_t expected_seq, uint32_t valid_frames,
                                             uint8_t &frame_seq) {
  for (uint32_t i = 0; i < valid_frames; ++i) {
    const uint8_t *frame = slot_data + GBUS_C2H_SLOT_HEADER_BYTES + static_cast<size_t>(i) * GBUS_C2H_SLOT_FRAME_BYTES;
    const unsigned words = static_cast<unsigned>(frame[1]) | (static_cast<unsigned>(frame[2]) << 8);
    if (frame[0] != frame_seq) {
      std::fprintf(stderr, "[fpga-host] GBus frame sequence mismatch slot_seq=%u frame=%u expected=%u actual=%u\n",
                   expected_seq, i, frame_seq, frame[0]);
      return false;
    }
    if (frame[3] != 2 || !words || words > 256 || !all_zero(frame + 4, frame + GBUS_C2H_SLOT_HEADER_BYTES) ||
        !all_zero(frame + GBUS_C2H_SLOT_HEADER_BYTES + 2 * words, frame + GBUS_C2H_SLOT_FRAME_BYTES)) {
      std::fprintf(stderr, "[fpga-host] GBus invalid Z16 frame header/tail slot_seq=%u frame=%u unit=%u words=%u\n",
                   expected_seq, i, frame[3], words);
      return false;
    }
    ++frame_seq;
  }
  return true;
}

void GbusTransport::c2h_log_slot_progress(uint64_t elapsed_ms, uint32_t valid_frames) {
  if (!timing_)
    return;
  const uint64_t slots_done = c2h_slot_count_;
  if (slots_done > 2 && (slots_done & (slots_done - 1)) != 0)
    return;
  std::fprintf(
      stderr,
      "[fpga-host] GBUS_TIMING c2h frames=%llu bytes=%llu elapsed_ms=%lld avg_frame_us=%.1f "
      "last_batch=%u dma_calls=%llu dma_us=%llu reg_calls=%llu reg_us=%llu "
      "write_calls=%llu write_us=%llu dispatch_us=%llu slots=%llu wire_bytes=%llu padding_bytes=%llu\n",
      static_cast<unsigned long long>(c2h_slot_frames_), static_cast<unsigned long long>(c2h_slot_valid_bytes_),
      static_cast<long long>(elapsed_ms),
      c2h_slot_frames_ ? static_cast<double>(elapsed_ms) * 1000.0 / static_cast<double>(c2h_slot_frames_) : 0.0,
      valid_frames, static_cast<unsigned long long>(c2h_dma_calls_), static_cast<unsigned long long>(c2h_dma_us_),
      static_cast<unsigned long long>(c2h_reg_calls_), static_cast<unsigned long long>(c2h_reg_us_),
      static_cast<unsigned long long>(c2h_write_calls_), static_cast<unsigned long long>(c2h_write_us_),
      static_cast<unsigned long long>(c2h_dispatch_us_.load(std::memory_order_relaxed)),
      static_cast<unsigned long long>(c2h_slot_count_), static_cast<unsigned long long>(c2h_slot_wire_bytes_),
      static_cast<unsigned long long>(c2h_slot_padding_bytes_));
}

void GbusTransport::c2h_slot_receiver() {
  using Clock = std::chrono::steady_clock;
  uint32_t expected = 0;
  uint8_t frame_seq = 0;
  const auto fail = [&](const char *reason) {
    std::fprintf(stderr, "[fpga-host] GBus %s slot_seq=%u running=%u\n", reason, expected,
                 running_.load(std::memory_order_acquire) ? 1U : 0U);
    record_async_failure(reason);
  };

  unsigned arm_attempts = 0;
  uint32_t ctrl = 0, status = 0;
  if (!c2h_arm_slot_capture(arm_attempts, ctrl, status)) {
    if (!signal_interrupted() && running_.load(std::memory_order_acquire)) {
      std::fprintf(stderr, "[fpga-host] GBus arm timeout attempts=%u ctrl=0x%08x status=0x%08x\n", arm_attempts, ctrl,
                   status);
      fail("could not arm before slot read; slot not released");
    }
    return;
  }
  std::fprintf(stderr, "[fpga-host] GBus receiver armed=1 arm_attempts=%u first_seq=0\n", arm_attempts);

  const auto started = Clock::now();
  auto last_progress = started;
  std::vector<uint8_t> slot;
  std::vector<uint8_t> block;

  while (running_.load(std::memory_order_acquire) && !signal_interrupted()) {
    const uint32_t index = expected & 1U;
    const uint64_t offset = GBUS_C2H_SLOT_APERTURE + static_cast<uint64_t>(index) * GBUS_C2H_SLOT_STRIDE;
    uint32_t valid = 0;
    bool got = false;
    unsigned reset_retries = 0;
    unsigned timeouts = 0;
    bool saw_published = false;
    unsigned published_dma_errors = 0;

    while (running_.load(std::memory_order_acquire) && !signal_interrupted()) {
      const uint64_t begin = monotonic_us();
      const GbusSlotDmaStatus dma_status = c2h_slot_dma_read(offset, GBUS_C2H_SLOT_READ_BYTES, slot);
      ++c2h_dma_calls_;
      c2h_dma_us_ += monotonic_us() - begin;

      if (dma_status == GbusSlotDmaStatus::SdkError) {
        // If trap handling or Ctrl-C stopped the transport while this preposted
        // read was blocked in RTL, exit cleanly without extra tail reads.
        if (!running_.load(std::memory_order_acquire) || signal_interrupted())
          break;

        uint32_t diag_status = 0, diag_pending = 0, diag_next = 0, diag_prod = 0;
        if (!c2h_slot_diagnostics(diag_status, diag_pending, diag_next, diag_prod)) {
          fail("active DMA failed and diagnostics are unavailable; slot not released");
          return;
        }
        if (!(diag_status & GBUS_C2H_STATUS_PRESENT) ||
            (diag_status & (GBUS_C2H_STATUS_FRAME_ERROR | GBUS_C2H_STATUS_PROTOCOL_ERROR))) {
          std::fprintf(stderr,
                       "[fpga-host] GBus hardware error diag status=0x%08x pending=%u next_seq=%u prod_seq=%u\n",
                       diag_status, diag_pending, diag_next, diag_prod);
          fail("RTL reported framing/protocol error; slot not released");
          return;
        }
        if (diag_next != expected || (c2h_slot_count_ > 0 && !(diag_status & GBUS_C2H_STATUS_ENABLED))) {
          std::fprintf(stderr,
                       "[fpga-host] GBus stream reset/desync diag status=0x%08x pending=%u next_seq=%u prod_seq=%u "
                       "expected=%u\n",
                       diag_status, diag_pending, diag_next, diag_prod, expected);
          fail("RTL stream reset or sequence desync mid-run; DiffTest cannot resync, restart fpga-host");
          return;
        }
        if (diag_pending > 0) {
          if (!saw_published) {
            // The DMA read that just failed may have been an empty-slot timeout
            // racing with publication; record that the slot is now published
            // and issue at least one read before counting post-publish errors.
            saw_published = true;
            std::fprintf(
                stderr, "[fpga-host] GBus slot_seq=%u published during wait (status=0x%08x pending=%u); retrying DMA\n",
                expected, diag_status, diag_pending);
            usleep(GBUS_C2H_POLL_US);
            continue;
          }
          ++published_dma_errors;
          if (published_dma_errors > GBUS_C2H_SLOT_READ_RETRIES) {
            std::fprintf(stderr,
                         "[fpga-host] GBus persistent DMA failure on published slot attempts=%u status=0x%08x "
                         "pending=%u next_seq=%u prod_seq=%u expected=%u\n",
                         published_dma_errors, diag_status, diag_pending, diag_next, diag_prod, expected);
            fail("persistent DMA failure on published slot; slot not released");
            return;
          }
          std::fprintf(stderr,
                       "[fpga-host] GBus DMA failed while slot_seq=%u is published (attempt=%u/%u, status=0x%08x "
                       "pending=%u); retrying\n",
                       expected, published_dma_errors, GBUS_C2H_SLOT_READ_RETRIES, diag_status, diag_pending);
          usleep(GBUS_C2H_POLL_US);
          continue;
        }
        ++timeouts;
        if (Clock::now() - last_progress >= std::chrono::seconds(GBUS_C2H_IDLE_TIMEOUT_SEC)) {
          std::fprintf(stderr,
                       "[fpga-host] GBus idle timeout diag status=0x%08x pending=%u next_seq=%u prod_seq=%u "
                       "expected=%u\n",
                       diag_status, diag_pending, diag_next, diag_prod, expected);
          fail("no slot progress; RTL wait kept timing out, slot not released");
          return;
        }
        if (timeouts == 1 || (timeouts & 0x3ffU) == 0) {
          std::fprintf(stderr,
                       "[fpga-host] GBus read timed out waiting for slot_seq=%u (attempt=%u, status=0x%08x "
                       "pending=%u); retrying\n",
                       expected, timeouts, diag_status, diag_pending);
        }
        if (c2h_slot_count_ == 0 && !(diag_status & GBUS_C2H_STATUS_ENABLED)) {
          if (!try_reg_write(GBUS_REG_C2H_CTRL, GBUS_C2H_CTRL_ENABLE)) {
            fail("re-arm write failed after timeout; slot not released");
            return;
          }
        }
        usleep(GBUS_C2H_POLL_US);
        continue;
      }

      if (dma_status != GbusSlotDmaStatus::Ok) {
        if (!running_.load(std::memory_order_acquire) || signal_interrupted())
          break;
        fail("local DMA-file error; slot not released");
        return;
      }

      if (!running_.load(std::memory_order_acquire) || signal_interrupted())
        break;

      uint32_t tag = 0, header_seq = 0;
      bool zero_tail = false;
      const SlotHeaderCheck hdr = parse_slot_header(slot.data(), expected, valid, tag, header_seq, zero_tail);
      if (hdr == SlotHeaderCheck::Valid) {
        got = true;
        break;
      }
      if (hdr == SlotHeaderCheck::AllZeroReset) {
        if (c2h_slot_count_ > 0) {
          std::fprintf(stderr,
                       "[fpga-host] GBus mid-run stream reset (all-zero header at slot_seq=%u); "
                       "DiffTest cannot resync\n",
                       expected);
          fail("mid-run stream reset detected; restart fpga-host");
          return;
        }
        if (reset_retries < GBUS_C2H_SLOT_READ_RETRIES) {
          ++reset_retries;
          std::fprintf(stderr, "[fpga-host] GBus slot_seq=%u returned an all-zero header (reset); retry=%u\n", expected,
                       reset_retries);
          if (!try_reg_write(GBUS_REG_C2H_CTRL, GBUS_C2H_CTRL_ENABLE)) {
            fail("re-arm write failed after reset response; slot not released");
            return;
          }
          usleep(1000);
          continue;
        }
      }
      std::fprintf(stderr,
                   "[fpga-host] GBus invalid slot header slot_seq=%u tag=0x%08x header_seq=%u valid=%u "
                   "zero_tail=%u; slot not released\n",
                   expected, tag, header_seq, valid, zero_tail ? 1U : 0U);
      fail("invalid slot header; slot not released");
      return;
    }

    if (!got)
      break;

    if (!c2h_validate_slot_frames(slot.data(), expected, valid, frame_seq)) {
      fail("frame validation failed; slot not released");
      return;
    }

    const size_t valid_bytes = static_cast<size_t>(valid) * GBUS_C2H_SLOT_FRAME_BYTES;
    block.assign(slot.begin() + GBUS_C2H_SLOT_HEADER_BYTES,
                 slot.begin() + GBUS_C2H_SLOT_HEADER_BYTES + static_cast<ptrdiff_t>(valid_bytes));
    if (!c2h_submit_batch(expected, std::move(block)))
      break;
    block.clear();

    const uint32_t returned = expected;
    expected = static_cast<uint32_t>(returned + 1U);
    if (!try_reg_write(GBUS_REG_C2H_AVAILABLE, returned)) {
      if (signal_interrupted())
        break;
      fail("slot return write failed; slot not released");
      return;
    }

    ++c2h_slot_count_;
    c2h_expected_next_seq_ = expected;
    c2h_slot_frames_ += valid;
    c2h_slot_valid_bytes_ += valid_bytes;
    c2h_slot_wire_bytes_ += GBUS_C2H_SLOT_READ_BYTES;
    c2h_slot_padding_bytes_ += GBUS_C2H_SLOT_READ_BYTES - GBUS_C2H_SLOT_HEADER_BYTES - valid_bytes;
    last_progress = Clock::now();

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    c2h_log_slot_progress(static_cast<uint64_t>(elapsed_ms), valid);
  }

  std::fprintf(stderr, "[fpga-host] GBus receiver stopped %s after slots=%llu frames=%llu wire_bytes=%llu\n",
               c2h_slot_failed_.load(std::memory_order_acquire) ? "on error" : "cleanly",
               static_cast<unsigned long long>(c2h_slot_count_), static_cast<unsigned long long>(c2h_slot_frames_),
               static_cast<unsigned long long>(c2h_slot_wire_bytes_));
}

void GbusTransport::c2h_drain_slots() {
  using Clock = std::chrono::steady_clock;
  const auto started = Clock::now();

  c2h_dispatch_stop_ = false;
  c2h_dispatch_thread_ = std::thread([this] { c2h_dispatch_worker(); });
  std::thread receiver([this] { c2h_slot_receiver(); });
  receiver.join();
  c2h_finish_dispatch();
  c2h_slot_cleanup_dma_file();

  // On a normal (non-signal, non-failed) exit after consuming at least one
  // slot, verify once before link teardown that the stream stayed enabled and
  // RTL applied the final CONSUME.
  if (!c2h_slot_failed_.load(std::memory_order_acquire) && !signal_interrupted() && c2h_slot_count_ > 0) {
    uint32_t final_status = 0;
    uint32_t final_next = 0;
    if (!try_reg_read(GBUS_REG_C2H_STATUS, final_status) || !try_reg_read(GBUS_REG_C2H_SLOT_NEXT_SEQ, final_next)) {
      record_async_failure("final post-consume verification read failed");
    } else if (!(final_status & GBUS_C2H_STATUS_PRESENT) ||
               (final_status & (GBUS_C2H_STATUS_FRAME_ERROR | GBUS_C2H_STATUS_PROTOCOL_ERROR))) {
      std::fprintf(stderr, "[fpga-host] GBus final check hardware error status=0x%08x next_seq=%u expected_next=%u\n",
                   final_status, final_next, c2h_expected_next_seq_);
      record_async_failure("RTL reported framing/protocol error before shutdown");
    } else if (!(final_status & GBUS_C2H_STATUS_ENABLED) || final_next != c2h_expected_next_seq_) {
      std::fprintf(stderr,
                   "[fpga-host] GBus final CONSUME was not applied status=0x%08x observed_next=%u expected_next=%u\n",
                   final_status, final_next, c2h_expected_next_seq_);
      record_async_failure("final CONSUME was not applied");
    }
  }

  if (timing_) {
    const auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count();
    std::fprintf(
        stderr,
        "[fpga-host] GBUS_TIMING c2h totals frames=%llu bytes=%llu slots=%llu "
        "elapsed_ms=%lld avg_frame_us=%.1f dma_calls=%llu dma_us=%llu "
        "reg_calls=%llu reg_us=%llu write_calls=%llu write_us=%llu dispatch_us=%llu "
        "wire_bytes=%llu padding_bytes=%llu wire_efficiency=%.2f%%\n",
        static_cast<unsigned long long>(c2h_slot_frames_), static_cast<unsigned long long>(c2h_slot_valid_bytes_),
        static_cast<unsigned long long>(c2h_slot_count_), static_cast<long long>(total_ms),
        c2h_slot_frames_ ? static_cast<double>(total_ms) * 1000.0 / static_cast<double>(c2h_slot_frames_) : 0.0,
        static_cast<unsigned long long>(c2h_dma_calls_), static_cast<unsigned long long>(c2h_dma_us_),
        static_cast<unsigned long long>(c2h_reg_calls_), static_cast<unsigned long long>(c2h_reg_us_),
        static_cast<unsigned long long>(c2h_write_calls_), static_cast<unsigned long long>(c2h_write_us_),
        static_cast<unsigned long long>(c2h_dispatch_us_.load(std::memory_order_relaxed)),
        static_cast<unsigned long long>(c2h_slot_wire_bytes_), static_cast<unsigned long long>(c2h_slot_padding_bytes_),
        c2h_slot_wire_bytes_
            ? 100.0 * static_cast<double>(c2h_slot_valid_bytes_) / static_cast<double>(c2h_slot_wire_bytes_)
            : 0.0);
  }

  if (c2h_slot_failed_.load(std::memory_order_acquire)) {
    std::string msg;
    {
      std::lock_guard<std::mutex> lock(fatal_error_mutex_);
      msg = fatal_error_;
    }
    fail_and_exit(msg.empty() ? "GBus hardware/decode error: terminating without releasing the failing slot"
                              : msg.c_str());
  }
}

// ------------------------------------------------------------------ dispatch

void GbusTransport::c2h_dispatch_range(uint32_t slot_seq, const uint8_t *packet, size_t packet_size) {
  if (packet_size % sizeof(DmaDiffPackge) != 0) {
    std::fprintf(stderr, "[fpga-host] GBus incomplete native record slot_seq=%u bytes=%zu\n", slot_seq, packet_size);
    record_async_failure("GBus incomplete native record in copied slot");
    return;
  }
  const uint64_t begin = monotonic_us();
  for (size_t offset = 0; offset < packet_size && running_.load(std::memory_order_acquire) && !signal_interrupted();
       offset += sizeof(DmaDiffPackge)) {
    DmaDiffPackge record;
    std::memcpy(&record, packet + offset, sizeof(record));
#if (DMA_PACKGE_PADDING > 0)
    if (record.padding[0] > 1) {
      std::fprintf(stderr, "[fpga-host] GBus invalid transport padding flag=%u slot_seq=%u offset=%zu\n",
                   record.padding[0], slot_seq, offset);
      record_async_failure("GBus invalid transport padding flag in copied slot");
      return;
    }
#endif
    if (!dma_packet_is_padding(record))
      v_difftest_Batch(record.diff_packge);
  }
  c2h_dispatch_us_.fetch_add(monotonic_us() - begin, std::memory_order_relaxed);
}

bool GbusTransport::c2h_submit_batch(uint32_t slot_seq, std::vector<uint8_t> &&payload) {
  std::unique_lock<std::mutex> lock(c2h_dispatch_mutex_);
  while (running_.load(std::memory_order_acquire) && !signal_interrupted() &&
         c2h_dispatch_queue_.size() >= GBUS_C2H_DISPATCH_QUEUE_LIMIT) {
    c2h_dispatch_cv_.wait_for(lock, std::chrono::milliseconds(50));
  }
  if (!running_.load(std::memory_order_acquire) || signal_interrupted())
    return false;
  c2h_dispatch_queue_.push_back(DispatchBlock{slot_seq, std::move(payload)});
  c2h_dispatch_cv_.notify_all();
  return true;
}

void GbusTransport::c2h_dispatch_worker() {
  DispatchWorkerScope worker_scope(this);
  Z16Decoder decoder;
  for (;;) {
    DispatchBlock block;
    bool interrupted = false;
    {
      std::unique_lock<std::mutex> lock(c2h_dispatch_mutex_);
      while (!c2h_dispatch_stop_ && running_.load(std::memory_order_acquire) && !signal_interrupted() &&
             c2h_dispatch_queue_.empty()) {
        c2h_dispatch_cv_.wait_for(lock, std::chrono::milliseconds(50));
      }
      if (!running_.load(std::memory_order_acquire) || signal_interrupted()) {
        interrupted = true;
      } else if (c2h_dispatch_queue_.empty()) {
        return;
      } else {
        block = std::move(c2h_dispatch_queue_.front());
        c2h_dispatch_queue_.pop_front();
        c2h_dispatch_cv_.notify_all();
      }
    }
    if (interrupted) {
      stop();
      return;
    }
    for (size_t offset = 0;
         offset < block.bytes.size() && running_.load(std::memory_order_acquire) && !signal_interrupted();
         offset += GBUS_C2H_SLOT_FRAME_BYTES) {
      const uint8_t *frame = block.bytes.data() + offset;
      if (!decoder.frame(frame, [this, slot_seq = block.slot_seq](const uint8_t *native) {
            c2h_dispatch_range(slot_seq, native, Z16Decoder::native_bytes);
          })) {
        const unsigned words = static_cast<unsigned>(frame[1]) | (static_cast<unsigned>(frame[2]) << 8);
        const bool tail_zero =
            words <= 256 && all_zero(frame + GBUS_C2H_SLOT_HEADER_BYTES + 2 * words, frame + GBUS_C2H_SLOT_FRAME_BYTES);
        std::fprintf(stderr,
                     "[fpga-host] GBus Z16 decode failed slot_seq=%u block_offset=%zu seq=%u count=%u unit=%u "
                     "header_zero=%u tail_zero=%u (slot already copied/queued for return)\n",
                     block.slot_seq, offset, frame[0], words, frame[3],
                     all_zero(frame + 4, frame + GBUS_C2H_SLOT_HEADER_BYTES) ? 1U : 0U, tail_zero ? 1U : 0U);
        record_async_failure("GBus Z16 decode error in copied slot");
        return;
      }
    }
  }
}

void GbusTransport::c2h_finish_dispatch() {
  if (!c2h_dispatch_thread_.joinable() || on_dispatch_thread())
    return;
  {
    std::lock_guard<std::mutex> lock(c2h_dispatch_mutex_);
    c2h_dispatch_stop_ = true;
  }
  c2h_dispatch_cv_.notify_all();
  c2h_dispatch_thread_.join();
}

// ------------------------------------------------------------------ BAR & H2C

void GbusTransport::fpga_io(uint64_t address, uint32_t value) {
  std::lock_guard<std::recursive_mutex> lock(runtime_mutex_);
  if (!initialized_) {
    fail_io_or_exit("GBus fpga_io called before initialization");
    return;
  }
  auto data = store_le32(value);
  const int rc =
      gbus_write(GBUS_PROTOTYPING_INSTANCE, board_, fpga_, GBUS_CONFIG_INSTANCE, GBUS_CONFIG_BASE + address, 1, data);
  if (rc != 1) {
    dprintf(STDERR_FILENO, "[fpga-host] GBus register write failed offset=0x%llx\n",
            static_cast<unsigned long long>(address));
    fail_io_or_exit("GBus register write failed");
    return;
  }
  if (address <= HOST_IO_ILA_SIZE && address % 4 == 0) {
    // Allow SimTop's 10-cycle cfgReset pulse to finish before reading back.
    if (address == HOST_IO_CFG_RESET && (value & 1u))
      usleep(1000);
    const uint32_t observed = fpga_io_read(address);
    if (c2h_slot_failed_.load(std::memory_order_acquire))
      return;
    if (address != HOST_IO_CFG_RESET && address != HOST_IO_MEM_INIT && address != HOST_IO_MEM_H2C &&
        observed != value) {
      std::fprintf(stderr, "[fpga-host] GBus BAR write readback mismatch offset=0x%llx wrote=0x%08x read=0x%08x\n",
                   static_cast<unsigned long long>(address), value, observed);
      fail_io_or_exit("GBus BAR write readback mismatch");
      return;
    }
  }
}

uint32_t GbusTransport::fpga_io_read(uint64_t address) {
  std::lock_guard<std::recursive_mutex> lock(runtime_mutex_);
  if (!initialized_) {
    fail_io_or_exit("GBus fpga_io_read called before initialization");
    return 0;
  }
  std::vector<uint8_t> data;
  if (gbus_read(GBUS_PROTOTYPING_INSTANCE, board_, fpga_, GBUS_CONFIG_INSTANCE, GBUS_CONFIG_BASE + address, 1, data) !=
          1 ||
      data.size() != 4) {
    std::fprintf(stderr, "[fpga-host] GBus register read failed offset=0x%llx\n",
                 static_cast<unsigned long long>(address));
    fail_io_or_exit("GBus register read failed");
    return 0;
  }
  return load_le32(data);
}

void GbusTransport::wait_fpga_io_done(uint64_t address, const char *tag) {
  std::lock_guard<std::recursive_mutex> lock(runtime_mutex_);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  uint32_t status = 0;
  do {
    status = fpga_io_read(address) & 3U;
    if (status == 2U) {
      std::fprintf(stderr, "[fpga-host] GBus %s complete (status=2)\n", tag);
      return;
    }
    if (status == 3U) {
      std::fprintf(stderr, "[fpga-host] GBus %s failed: address range exceeds AXI width\n", tag);
      fail_and_exit("GBus memory operation failed");
    }
    usleep(1000);
  } while (std::chrono::steady_clock::now() < deadline);
  std::fprintf(stderr, "[fpga-host] GBus timeout waiting for %s (last status=%u)\n", tag, status);
  fail_and_exit("GBus memory operation timed out");
}

void GbusTransport::h2c_load_workload(const void *payload, uint64_t size) {
  std::lock_guard<std::recursive_mutex> lock(runtime_mutex_);
  if (!initialized_ || !payload || !size)
    fail_and_exit("GBus DMA workload requires initialized transport and non-empty payload");
  if (size % 32 || size > std::numeric_limits<size_t>::max())
    fail_and_exit("GBus padded H2C payload must be 32-byte aligned");

  const auto *bytes = static_cast<const uint8_t *>(payload);
  const auto h2c_begin = std::chrono::steady_clock::now();
  uint64_t h2c_requests = 0;
  for (uint64_t offset = 0; offset < size; offset += GBUS_H2C_CHUNK_BYTES) {
    const size_t count =
        static_cast<size_t>((size - offset) < GBUS_H2C_CHUNK_BYTES ? (size - offset) : GBUS_H2C_CHUNK_BYTES);
    // H2CAXIs2Mem ignores AXI addresses and streams sequentially into physical
    // DRAM from 0x80000000.  Wrap port-0 offsets inside [0, GBUS_C2H_SLOT_APERTURE)
    // so >251 MiB images load cleanly without overlapping the C2H aperture.
    const uint64_t wire_offset = offset % GBUS_C2H_SLOT_APERTURE;
    std::vector<uint8_t> data(bytes + offset, bytes + offset + count);
    if (gbus_dma_write(GBUS_PROTOTYPING_INSTANCE, board_, fpga_, GBUS_DDR_INSTANCE, wire_offset, count, GBUS_CHANNEL,
                       GBUS_PORT, data) != 1) {
      std::fprintf(stderr, "[fpga-host] GBus DMA workload write failed offset=0x%llx wire=0x%llx size=%zu\n",
                   static_cast<unsigned long long>(offset), static_cast<unsigned long long>(wire_offset), count);
      fail_and_exit("GBus DMA workload write failed");
    }
    ++h2c_requests;
  }
  if (timing_) {
    const auto h2c_us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - h2c_begin).count();
    std::fprintf(stderr,
                 "[fpga-host] GBUS_TIMING h2c bytes=%llu chunk=%llu requests=%llu elapsed_us=%lld avg_us=%.1f\n",
                 static_cast<unsigned long long>(size), static_cast<unsigned long long>(GBUS_H2C_CHUNK_BYTES),
                 static_cast<unsigned long long>(h2c_requests), static_cast<long long>(h2c_us),
                 h2c_requests ? static_cast<double>(h2c_us) / static_cast<double>(h2c_requests) : 0.0);
  }
  std::fprintf(stderr, "[fpga-host] GBus DMA workload queued %llu bytes\n", static_cast<unsigned long long>(size));
}
