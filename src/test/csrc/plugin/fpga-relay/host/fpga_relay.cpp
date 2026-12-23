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
#include "fpga_relay.h"
#include "wire.h"
#include "xdma.h"
#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <new>
#include <pthread.h>
#include <sys/mman.h>
using namespace fpga_relay;

namespace {
constexpr PacketLayout HOST_LAYOUT{
  DMA_PACKGE_NUM,
  CONFIG_DIFFTEST_BATCH_BYTELEN,
  static_cast<uint32_t>(sizeof(DmaDiffPackge)),
};
static_assert(HOST_LAYOUT.packet_bytes() == sizeof(FpgaPackgeHead), "FpgaPackgeHead layout mismatch");
static_assert(HOST_LAYOUT.valid(), "invalid FpgaPackgeHead layout for relay");

static ZSTD_DCtx *create_zstd_dctx() {
  ZSTD_DCtx *dctx = ZSTD_createDCtx();
  if (dctx)
    ZSTD_DCtx_setParameter(dctx, ZSTD_d_windowLogMax, MAX_ZSTD_WINDOW_LOG);
  return dctx;
}

static bool ensure_stream_started(int fd, uint8_t &started) {
  if (!started) {
    if (!put(fd, STREAM_START))
      return false;
    started = true;
  }
  return true;
}

struct ChannelDecoder {
  ZSTD_DCtx *dctx = nullptr;
  std::vector<uint8_t> wire_buf;
  std::vector<uint8_t> decoded_buf;
  bool eof = false;
  int fatal_err = 0;
  uint8_t expected_slab_idx = 0;
  uint64_t total_raw = 0;
  uint64_t total_wire = 0;

  ChannelDecoder() : dctx(create_zstd_dctx()) {}
  ~ChannelDecoder() {
    if (total_wire > 0) {
      double raw_mb = total_raw / (1024.0 * 1024.0);
      double wire_mb = total_wire / (1024.0 * 1024.0);
      fprintf(stderr, "[fpga-host relay] decoded raw=%.2fMB from wire=%.2fMB (ratio=%.2fx)\n", raw_mb, wire_mb,
              raw_mb / wire_mb);
    }
    if (dctx)
      ZSTD_freeDCtx(dctx);
  }
};
struct SharedCommandLock {
  pthread_mutex_t mutex;
  std::atomic<bool> poisoned{false};
};

class CommandLockGuard {
public:
  explicit CommandLockGuard(SharedCommandLock *lock) : lock_(lock) {
    if (!lock_) {
      err_ = EINVAL;
      return;
    }
    const int rc = pthread_mutex_lock(&lock_->mutex);
    if (rc == EOWNERDEAD) {
      // A forked child died mid-RPC; the shared control TCP stream may be desynchronized.
      lock_->poisoned.store(true, std::memory_order_release);
      pthread_mutex_consistent(&lock_->mutex);
      pthread_mutex_unlock(&lock_->mutex);
      err_ = EIO;
      return;
    }
    if (rc != 0) {
      err_ = rc;
      return;
    }
    if (lock_->poisoned.load(std::memory_order_acquire)) {
      pthread_mutex_unlock(&lock_->mutex);
      err_ = EIO;
      return;
    }
    locked_ = true;
  }

  ~CommandLockGuard() {
    if (locked_)
      pthread_mutex_unlock(&lock_->mutex);
  }

  bool ok() const {
    return locked_;
  }
  int error() const {
    return err_;
  }

  CommandLockGuard(const CommandLockGuard &) = delete;
  CommandLockGuard &operator=(const CommandLockGuard &) = delete;

private:
  SharedCommandLock *lock_ = nullptr;
  int err_ = 0;
  bool locked_ = false;
};

static SharedCommandLock *create_shared_command_lock() {
  void *mem = mmap(nullptr, sizeof(SharedCommandLock), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  require(mem != MAP_FAILED, "relay shared command lock mmap");
  auto *lock = new (mem) SharedCommandLock();
  pthread_mutexattr_t attr;
  int err = pthread_mutexattr_init(&attr);
  if (!err) {
    err = pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED);
    if (!err)
      err = pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST);
    if (!err)
      err = pthread_mutex_init(&lock->mutex, &attr);
    pthread_mutexattr_destroy(&attr);
  }
  if (err) {
    munmap(mem, sizeof(SharedCommandLock));
    errno = err;
    require(false, "relay shared command lock init");
  }
  return lock;
}
} // namespace

struct FpgaRelayClient::Impl {
  pid_t owner = 0;
  SharedCommandLock *command_lock = nullptr;
  std::vector<std::unique_ptr<ChannelDecoder>> decoders;

  explicit Impl(pid_t owner_pid) : owner(owner_pid), command_lock(create_shared_command_lock()) {}
  ~Impl() {
    if (command_lock) {
      if (getpid() == owner)
        pthread_mutex_destroy(&command_lock->mutex);
      munmap(command_lock, sizeof(SharedCommandLock));
    }
  }
};

static int handle_eof_frame(ChannelDecoder *dec, uint32_t aux, size_t payload_size) {
  if (payload_size != 0) {
    dec->fatal_err = EPROTO;
    errno = EPROTO;
    return -1;
  }
  if (aux == 0) {
    dec->eof = true;
    return 0;
  }
  if (aux == ETIMEDOUT) {
    errno = ETIMEDOUT;
    return -1;
  }
  dec->fatal_err = static_cast<int>(aux);
  errno = dec->fatal_err;
  return -1;
}

bool FpgaRelayClient::enabled() {
  return getenv("FPGA_RELAY_LISTEN") != nullptr;
}

bool FpgaRelayClient::compressed_pool_enabled() {
  const char *v = getenv("FPGA_RELAY_COMPRESSED_POOL");
  return !v || (strcmp(v, "0") != 0 && strcmp(v, "false") != 0 && strcmp(v, "off") != 0);
}

size_t FpgaRelayClient::compressed_pool_bytes(size_t default_slots) {
  // Minimum 16 MiB ring ensures ring_bytes / 2 (8 MiB) strictly exceeds MAX_WIRE_PAYLOAD (~4.6 MiB).
  if (const char *mb_env = getenv("FPGA_RELAY_POOL_MB")) {
    char *end = nullptr;
    errno = 0;
    unsigned long mb = strtoul(mb_env, &end, 10);
    if (mb_env[0] < '0' || mb_env[0] > '9' || !end || *end || errno == ERANGE || mb < 16 || mb > 4096) {
      errno = EINVAL;
      require(false, "FPGA_RELAY_POOL_MB must be an integer in [16, 4096]");
    }
    size_t p2 = size_t(16) << 20;
    while (p2 < (size_t(mb) << 20))
      p2 <<= 1;
    return p2;
  }
  size_t raw_bytes = default_slots * sizeof(FpgaPackgeHead);
  size_t target = std::max<size_t>(16u << 20, raw_bytes / 12);
  size_t p2 = 16u << 20;
  while (p2 < target && p2 < (256u << 20))
    p2 <<= 1;
  return p2;
}

struct FpgaRelaySlabDecoder::Impl {
  ZSTD_DCtx *dctx = nullptr;
  std::vector<uint8_t> raw_scratch;
  Impl() : dctx(create_zstd_dctx()) {}
  ~Impl() {
    if (dctx)
      ZSTD_freeDCtx(dctx);
  }
};

FpgaRelaySlabDecoder::FpgaRelaySlabDecoder() : impl(std::make_unique<Impl>()) {}
FpgaRelaySlabDecoder::~FpgaRelaySlabDecoder() = default;

bool FpgaRelaySlabDecoder::decode_to_beats(uint32_t frame_type, uint64_t aux, const uint8_t *payload,
                                           uint32_t payload_bytes, std::vector<uint8_t> &beats_out) {
  if (!impl || !impl->dctx) {
    errno = ENOMEM;
    return false;
  }
  if (frame_type == FRAME_MASK32) {
    if (!decode_mask32_to_beats(payload, payload_bytes, HOST_LAYOUT, impl->dctx, beats_out)) {
      errno = EPROTO;
      return false;
    }
    return true;
  }
  if (frame_type == FRAME_RAW) {
    uint32_t raw_sz = static_cast<uint32_t>(aux & 0xffffffffu);
    uint8_t expected_idx = static_cast<uint8_t>((aux >> 32) & 0xffu);
    const uint8_t *raw_ptr = payload;
    size_t raw_len = payload_bytes;
    constexpr size_t pkt_bytes = sizeof(FpgaPackgeHead);
    if (raw_sz > 0) {
      if (raw_sz > MAX_BLOCK || (raw_sz % pkt_bytes) != 0) {
        errno = EPROTO;
        return false;
      }
      impl->raw_scratch.resize(raw_sz);
      if (!zstd_oneshot_decompress_exact(impl->dctx, payload, payload_bytes, impl->raw_scratch.data(), raw_sz)) {
        errno = EPROTO;
        return false;
      }
      raw_ptr = impl->raw_scratch.data();
      raw_len = raw_sz;
    } else if ((raw_len % pkt_bytes) != 0) {
      errno = EPROTO;
      return false;
    }
    const size_t npkts = raw_len / pkt_bytes;
    beats_out.clear();
    beats_out.reserve(npkts * HOST_LAYOUT.payload_bytes());
    for (size_t p = 0; p < npkts; ++p) {
      const auto *pkt = reinterpret_cast<const FpgaPackgeHead *>(raw_ptr + p * pkt_bytes);
      const uint8_t want = static_cast<uint8_t>(expected_idx + p);
      for (int b = 0; b < DMA_PACKGE_NUM; ++b) {
        const DmaDiffPackge &entry = pkt->diff_packge[b];
        if (entry.packge_idx != want) {
          beats_out.clear();
          errno = EPROTO;
          return false;
        }
#if (DMA_PACKGE_PADDING > 0)
        // Match dma_packet_is_padding(): padding[0]==1 is transport padding (discard), >1 is invalid.
        if (entry.padding[0] > 1) {
          beats_out.clear();
          errno = EPROTO;
          return false;
        }
        if (entry.padding[0] == 0)
#endif
          beats_out.insert(beats_out.end(), entry.diff_packge, entry.diff_packge + CONFIG_DIFFTEST_BATCH_BYTELEN);
      }
    }
    return true;
  }
  errno = EPROTO;
  return false;
}

std::unique_ptr<FpgaRelaySlabDecoder> FpgaRelayClient::create_slab_decoder() const {
  return std::make_unique<FpgaRelaySlabDecoder>();
}

int FpgaRelayClient::read_raw_slab(unsigned channel, uint32_t &frame_type, uint64_t &slab_aux,
                                   std::vector<uint8_t> &payload) {
  int fd = streams.at(channel);
  if (!ensure_stream_started(fd, started[channel]))
    return -1;
  ChannelDecoder *dec = impl->decoders.at(channel).get();
  if (dec->fatal_err) {
    errno = dec->fatal_err;
    return -1;
  }
  if (dec->eof)
    return 0;
  uint32_t aux = 0;
  if (!recv_frame(fd, frame_type, aux, payload)) {
    dec->fatal_err = errno ? errno : EIO;
    errno = dec->fatal_err;
    return -1;
  }
  dec->total_wire += 12 + payload.size();
  if (frame_type == FRAME_EOF)
    return handle_eof_frame(dec, aux, payload.size());
  constexpr size_t pkt_bytes = sizeof(FpgaPackgeHead);
  if (frame_type == FRAME_MASK32 && HOST_LAYOUT.supports_mask32() && payload.size() >= 20) {
    uint32_t npkts = get_le32(payload.data());
    if (npkts >= 1 && npkts <= HOST_LAYOUT.max_frame_pkts() && static_cast<uint8_t>(aux) == dec->expected_slab_idx) {
      slab_aux = aux;
      dec->expected_slab_idx = static_cast<uint8_t>(dec->expected_slab_idx + npkts);
      dec->total_raw += static_cast<uint64_t>(npkts) * pkt_bytes;
      return 1;
    }
  } else if (frame_type == FRAME_RAW) {
    size_t raw_sz = (aux > 0) ? static_cast<size_t>(aux) : payload.size();
    if (raw_sz > 0 && raw_sz <= MAX_BLOCK && (raw_sz % pkt_bytes) == 0) {
      slab_aux = static_cast<uint64_t>(aux) | (static_cast<uint64_t>(dec->expected_slab_idx) << 32);
      dec->expected_slab_idx = static_cast<uint8_t>(dec->expected_slab_idx + raw_sz / pkt_bytes);
      dec->total_raw += raw_sz;
      return 1;
    }
  }
  dec->fatal_err = EPROTO;
  errno = EPROTO;
  return -1;
}

FpgaRelayClient::FpgaRelayClient(size_t packet_bytes, unsigned channels) : owner(getpid()) {
  std::string token = token_file(getenv("FPGA_RELAY_TOKEN_FILE"));
  const char *port_string = getenv("FPGA_RELAY_PORT");
  require(port_string != nullptr, "FPGA_RELAY_PORT is required");
  char *end = nullptr;
  unsigned long port = strtoul(port_string, &end, 10);
  require(end && !*end && port <= 65535, "invalid FPGA_RELAY_PORT");
  sockaddr_in address = endpoint(getenv("FPGA_RELAY_LISTEN"), port);
  require(channels && channels <= 16 && packet_bytes == HOST_LAYOUT.packet_bytes(), "invalid relay profile");
  int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  require(listener >= 0, "relay listener socket");
  try {
    int yes = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    require(bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0 && listen(listener, 16) == 0,
            "relay listen");
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
    auto accept_peer = [&]() {
      int remaining =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count();
      pollfd p{listener, POLLIN, 0};
      errno = ETIMEDOUT;
      require(remaining > 0 && poll(&p, 1, remaining) > 0, "relay connection deadline");
      int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
      require(fd >= 0, "relay accept");
      socket_timeout(fd, std::max(1, (remaining + 999) / 1000));
      if (!authenticate(fd, token, true)) {
        close(fd);
        errno = EACCES;
        require(false, "relay authentication");
      }
      return fd;
    };
    control = accept_peer();
    tune_socket(control, true);
    require(put(control, channels) && put(control, packet_bytes) && put(control, HOST_LAYOUT.packge_num) &&
                put(control, HOST_LAYOUT.batch_bytes) && put(control, HOST_LAYOUT.entry_bytes),
            "relay send profile");
    uint32_t status;
    require(get(control, status) && !status, "relay open control device");
    for (unsigned i = 0; i < channels; ++i) {
      int fd = accept_peer();
      tune_socket(fd, false);
      streams.push_back(fd);
      require(get(fd, status) && status == i && get(fd, status) && !status, "relay open C2H device");
    }
    started.resize(channels);
    offset.resize(channels);
    impl = std::make_unique<Impl>(owner);
    impl->decoders.reserve(channels);
    for (unsigned i = 0; i < channels; ++i)
      impl->decoders.push_back(std::make_unique<ChannelDecoder>());
    socket_timeout(control);
    for (int fd: streams)
      socket_timeout(fd);
    close(listener);
    printf("[fpga-host] FPGA relay connected: %u channels, %zu bytes/packet\n", channels, packet_bytes);
  } catch (...) {
    close(listener);
    stop();
    if (control >= 0) {
      shutdown(control, SHUT_RDWR);
      close(control);
    }
    for (int fd: streams)
      close(fd);
    impl.reset();
    throw;
  }
}

FpgaRelayClient::~FpgaRelayClient() {
  stop();
  if (control >= 0) {
    if (getpid() == owner)
      shutdown(control, SHUT_RDWR);
    close(control);
  }
  for (int fd: streams)
    close(fd);
}

void FpgaRelayClient::stop() {
  if (getpid() != owner)
    return;
  // Cancel C2H streams only; keep the control socket open until ~FpgaRelayClient()
  // so fpga_finish() can complete the final HOST_IO_LINK_ENABLE=false BAR write.
  for (int fd: streams)
    shutdown(fd, SHUT_RDWR);
}

ssize_t FpgaRelayClient::read(unsigned channel, void *buffer, size_t size) {
  int fd = streams.at(channel);
  if (!ensure_stream_started(fd, started[channel]))
    return -1;
  ChannelDecoder *dec = impl->decoders.at(channel).get();
  if (dec->fatal_err) {
    errno = dec->fatal_err;
    return -1;
  }
  while (offset[channel] == dec->decoded_buf.size()) {
    if (dec->eof)
      return 0;
    uint32_t ftype = 0, aux = 0;
    if (!recv_frame(fd, ftype, aux, dec->wire_buf)) {
      dec->decoded_buf.clear();
      dec->fatal_err = errno ? errno : EIO;
      errno = dec->fatal_err;
      return -1;
    }
    dec->total_wire += 12 + dec->wire_buf.size();
    offset[channel] = 0;
    dec->decoded_buf.clear();

    if (ftype == FRAME_EOF) {
      return handle_eof_frame(dec, aux, dec->wire_buf.size());
    } else if (ftype == FRAME_RAW) {
      if (aux == 0) {
        dec->decoded_buf.swap(dec->wire_buf);
      } else {
        if (aux > MAX_BLOCK || !dec->dctx) {
          dec->fatal_err = EPROTO;
          errno = EPROTO;
          return -1;
        }
        dec->decoded_buf.resize(aux);
        if (!zstd_oneshot_decompress_exact(dec->dctx, dec->wire_buf.data(), dec->wire_buf.size(),
                                           dec->decoded_buf.data(), aux)) {
          dec->decoded_buf.clear();
          dec->fatal_err = EPROTO;
          errno = EPROTO;
          return -1;
        }
      }
      dec->total_raw += dec->decoded_buf.size();
    } else if (ftype == FRAME_MASK32) {
      if (!dec->dctx || !decode_mask32_slab(dec->wire_buf.data(), dec->wire_buf.size(), static_cast<uint8_t>(aux),
                                            HOST_LAYOUT, dec->dctx, dec->decoded_buf)) {
        dec->decoded_buf.clear();
        dec->fatal_err = EPROTO;
        errno = EPROTO;
        return -1;
      }
      dec->total_raw += dec->decoded_buf.size();
    } else {
      dec->fatal_err = EPROTO;
      errno = EPROTO;
      return -1;
    }
  }
  size_t n = std::min(size, dec->decoded_buf.size() - offset[channel]);
  memcpy(buffer, dec->decoded_buf.data() + offset[channel], n);
  offset[channel] += n;
  return n;
}

ssize_t FpgaRelayClient::write(const void *buffer, size_t size) {
  CommandLockGuard lock(impl ? impl->command_lock : nullptr);
  if (!lock.ok()) {
    errno = lock.error();
    return -1;
  }
  size = std::min<size_t>(size, MAX_BLOCK);
  uint32_t status, written;
  if (!put(control, H2C) || !put(control, size) || !io(control, const_cast<void *>(buffer), size, true) ||
      !get(control, status) || !get(control, written))
    return -1;
  if (status || written > size) {
    errno = status ? status : EPROTO;
    return -1;
  }
  return written;
}

uint32_t FpgaRelayClient::read32(uint64_t address) {
  CommandLockGuard lock(impl ? impl->command_lock : nullptr);
  if (!lock.ok()) {
    errno = lock.error();
    require(false, "relay control lock");
  }
  uint32_t status, value;
  require(address <= UINT32_MAX && address % 4 == 0, "relay MMIO address");
  require(put(control, READ32) && put(control, address) && get(control, status) && get(control, value), "relay read32");
  errno = status;
  require(!status, "relay device read32");
  return value;
}

void FpgaRelayClient::write32(uint64_t address, uint32_t value) {
  CommandLockGuard lock(impl ? impl->command_lock : nullptr);
  if (!lock.ok()) {
    errno = lock.error();
    require(false, "relay control lock");
  }
  uint32_t status;
  require(address <= UINT32_MAX && address % 4 == 0, "relay MMIO address");
  uint32_t request[] = {htonl(WRITE32), htonl(static_cast<uint32_t>(address)), htonl(value)};
  require(io(control, request, sizeof(request), true) && get(control, status), "relay write32");
  errno = status;
  require(!status, "relay device write32");
}

bool FpgaRelayClient::finish_stream() {
  if (getpid() != owner || control < 0)
    return true;
  stop();
  CommandLockGuard lock(impl ? impl->command_lock : nullptr);
  if (!lock.ok()) {
    fprintf(stderr, "[fpga-host] relay finish_stream lock failed: %s\n", strerror(lock.error()));
    errno = lock.error();
    return false;
  }
  uint32_t request[] = {htonl(STOP_STREAM), htonl(0)};
  uint32_t status = 0;
  if (!io(control, request, sizeof(request), true) || !get(control, status)) {
    fprintf(stderr, "[fpga-host] relay finish_stream RPC failed: %s\n", strerror(errno ? errno : EPROTO));
    return false;
  }
  if (status != 0) {
    errno = static_cast<int>(status);
    fprintf(stderr, "[fpga-host] relay daemon reported final stream verification error: %s\n", strerror(errno));
    return false;
  }
  return true;
}
