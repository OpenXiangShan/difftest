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
#include "xdma.h"
#include "difftest-dpic.h"
#include "fork_ref/fork_ref.h"
#include "mpool.h"
#include "ram.h"
#include "reftrace/refdrive_trace.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <inttypes.h>
#include <iostream>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <sys/mman.h>
#include <unistd.h>

#define XDMA_USER       "/dev/xdma0_user"
#define XDMA_BYPASS     "/dev/xdma0_bypass"
#define XDMA_C2H_DEVICE "/dev/xdma0_c2h_"
#define XDMA_H2C_DEVICE "/dev/xdma0_h2c_0"
MemoryIdxPool *g_packet_pool = nullptr;

static const size_t H2C_AXIS_BYTES = CONFIG_DIFFTEST_HOST_AXIS_BYTES;

FpgaXdma::FpgaXdma(bool fork_readers, size_t pool_slots, bool batch_read) {
#ifndef FPGA_SIM
  if (FpgaRelayClient::enabled()) {
    if (batch_read) {
      fprintf(stderr, "[fpga-host] --xdma-batch-read requires local XDMA\n");
      exit(EXIT_FAILURE);
    }
    relay = std::make_unique<FpgaRelayClient>(sizeof(FpgaPackgeHead), CONFIG_DMA_CHANNELS);
  }
#endif

#ifdef USE_THREAD_MEMPOOL
  this->fork_readers = fork_readers;
  this->batch_read = batch_read;
  const size_t nominal_slots = fork_readers ? pool_slots : NUM_BLOCKS;
  use_compressed_pool = relay && (CONFIG_DMA_CHANNELS <= 1) && FpgaRelayClient::compressed_pool_enabled();
  if (use_compressed_pool) {
    const size_t ring_bytes = FpgaRelayClient::compressed_pool_bytes(nominal_slots);
    packet_pool = std::make_unique<MemoryIdxPool>(sizeof(FpgaPackgeHead), nominal_slots, ring_bytes);
    printf("[fpga-host] CompressedSlabPool enabled: %zu MiB ring (vs %.1f MiB raw %zuB pool)\n", ring_bytes >> 20,
           (nominal_slots * sizeof(FpgaPackgeHead)) / (1024.0 * 1024.0), sizeof(FpgaPackgeHead));
  } else {
    packet_pool = std::make_unique<MemoryIdxPool>(sizeof(FpgaPackgeHead), nominal_slots);
  }
  if (fork_readers)
    g_packet_pool = packet_pool.get();
#endif

  if (relay)
    return;

  for (int i = 0; i < CONFIG_DMA_CHANNELS; i++) {
    char c2h_device[64];
    sprintf(c2h_device, "%s%d", XDMA_C2H_DEVICE, i);
#ifdef FPGA_SIM
    xdma_sim_open(i, true);
#else
    xdma_c2h_fd[i] = open(c2h_device, O_RDONLY);
    if (xdma_c2h_fd[i] == -1) {
      std::cout << c2h_device << std::endl;
      perror("Failed to open XDMA device");
      exit(-1);
    }
    std::cout << "XDMA link " << c2h_device << std::endl;
#endif // FPGA_SIM
  }
#ifdef FPGA_SIM
  xdma_sim_axilite_open(true);
  xdma_sim_workload_open(true);
  xdma_sim_h2c_open(0, true);
#endif // FPGA_SIM
#if defined(CONFIG_USE_XDMA_H2C) && !defined(FPGA_SIM)
  xdma_h2c_fd = open(XDMA_H2C_DEVICE, O_WRONLY | O_TRUNC);
  if (xdma_h2c_fd == -1) {
    std::cout << XDMA_H2C_DEVICE << std::endl;
    perror("Failed to open XDMA device");
    exit(-1);
  }
  std::cout << "XDMA link " << XDMA_H2C_DEVICE << std::endl;
#endif
}

FpgaXdma::~FpgaXdma() {
#ifdef USE_THREAD_MEMPOOL
  if (g_packet_pool == packet_pool.get())
    g_packet_pool = nullptr;
#endif
#ifdef FPGA_SIM
  for (int i = 0; i < CONFIG_DMA_CHANNELS; i++) {
    xdma_sim_close(i);
  }
  xdma_sim_workload_close(true);
  xdma_sim_h2c_close(0);
  xdma_sim_axilite_close();
#endif // FPGA_SIM
}

void FpgaXdma::wait_fpga_io_done(uint64_t address, const char *tag) {
  const int max_retry = 600000; // 10 minute
  for (int retry = 0; retry < max_retry; retry++) {
    uint32_t status = fpga_io_read(address) & 0x3;
    if (status == 0x2) {
      return;
    }
    if (status == 0x3) {
      fprintf(stderr, "[fpga-host] %s failed: address range, H2C protocol or AXI write error\n", tag);
      exit(1);
    }
    usleep(1000);
  }
  fprintf(stderr, "[fpga-host] timeout waiting for %s\n", tag);
  exit(1);
}

void FpgaXdma::init_memory(uint64_t ram_size, uint32_t seed) {
  const uint32_t ram_size_mb = ram_size >> 20;
  fpga_io(HOST_IO_SEED, seed);
  fpga_io(HOST_IO_RAM_SIZE_MB, ram_size_mb);
  printf("[fpga-host] init mem with seed = %u, size = %uMB\n", seed, ram_size_mb);
  const uint32_t init_mem_start = uptime();
  fpga_io(HOST_IO_MEM_INIT, true);
  wait_fpga_io_done(HOST_IO_MEM_INIT, seed ? "memory random init" : "memory zero init");
  printf("[fpga-host] init mem done, elapsed = %ums\n", uptime() - init_mem_start);
}

#ifdef CONFIG_USE_XDMA_H2C
void FpgaXdma::h2c_write(const void *data, size_t len, bool is_last) {
  const char *buf = static_cast<const char *>(data);
#ifdef FPGA_SIM
  constexpr uint64_t tkeep = UINT64_MAX >> (64 - std::min<size_t>(64, H2C_AXIS_BYTES));
  for (size_t offset = 0; offset < len; offset += H2C_AXIS_BYTES) {
    const bool last = is_last && offset + H2C_AXIS_BYTES == len;
    if (xdma_sim_h2c_write(0, buf + offset, tkeep, last, H2C_AXIS_BYTES) != static_cast<int>(H2C_AXIS_BYTES)) {
      fprintf(stderr, "[fpga-host] FPGA_SIM H2C shared-memory write failed\n");
      exit(-1);
    }
  }
#else
  (void)is_last;
  size_t offset = 0;
  while (offset < len) {
    const size_t request = std::min<size_t>(64u << 20, len - offset); // 64MB per transfer
    ssize_t written = relay ? relay->write(buf + offset, request) : write(xdma_h2c_fd, buf + offset, request);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      perror("[fpga-host] H2C write failed");
      exit(-1);
    }
    if (written == 0) {
      fprintf(stderr, "[fpga-host] H2C zero write at offset=%zu\n", offset);
      exit(-1);
    }
    offset += written;
  }
#endif // FPGA_SIM
}

void FpgaXdma::h2c_load_workload(const void *payload, uint64_t image_size, uint64_t ram_size, bool random_mem,
                                 bool allow_sparse) {
  constexpr size_t MiB = 1u << 20;
  if (!payload || !image_size || ram_size < image_size || image_size % MiB || ram_size % MiB) {
    fprintf(stderr, "[fpga-host] H2C requires a non-empty image fitting in RAM and MiB-aligned sizes\n");
    exit(EXIT_FAILURE);
  }
  const bool use_sparse = allow_sparse && ((fpga_io_read(HOST_IO_MEM_H2C) & HOST_IO_MEM_H2C_CAP_SPARSE) != 0);
  if (!use_sparse && !random_mem && ram_size > image_size)
    init_memory(ram_size, 0);

  const uint64_t total_bytes = (use_sparse && !random_mem) ? ram_size : image_size;
  printf("[fpga-host] H2C workload size: %" PRIu64 " bytes (%" PRIu64 "MB)\n", image_size, image_size >> 20);
  const uint32_t h2c_start = uptime();
  fpga_io(HOST_IO_RAM_SIZE_MB, static_cast<uint32_t>(ram_size >> 20));
  fpga_io(HOST_IO_H2C_SIZE_MB, static_cast<uint32_t>(total_bytes >> 20));
  fpga_io(HOST_IO_MEM_H2C, HOST_IO_MEM_H2C_ENABLE | (use_sparse ? HOST_IO_MEM_H2C_SPARSE : 0u));

  uint64_t queued = 0;
  uint64_t runs = 0;
  uint64_t zero_bytes = 0;
  if (use_sparse) {
    static_assert(H2C_AXIS_BYTES >= 8 && H2C_AXIS_BYTES % 4 == 0 && 4096 % H2C_AXIS_BYTES == 0,
                  "H2C_AXIS_BYTES must be >= 8, 4-byte aligned, and divide 4096");
    constexpr uint32_t TAG_RAW = 0x48324352u, TAG_ZERO = 0x4832435au;
    constexpr size_t PAGE_BYTES = 4096, STAGE_BYTES = 4u << 20;
    const auto *image = static_cast<const uint8_t *>(payload);
    std::vector<uint8_t> stage;
    stage.reserve(STAGE_BYTES);
    auto flush = [&](bool last) {
      h2c_write(stage.data(), stage.size(), last);
      stage.clear();
    };
    auto append = [&](const void *data, size_t len) {
      const auto *bytes = static_cast<const uint8_t *>(data);
      queued += len;
      if (!stage.empty() && stage.size() + len > STAGE_BYTES)
        flush(false);
      // Keep the final full block staged so only flush(true) marks the last beat.
      while (len > STAGE_BYTES) {
        h2c_write(bytes, STAGE_BYTES, false);
        bytes += STAGE_BYTES;
        len -= STAGE_BYTES;
      }
      stage.insert(stage.end(), bytes, bytes + len);
    };

    scan_sparse_memory(payload, image_size, total_bytes, PAGE_BYTES, [&](const SparseMemoryRun &run) {
      const uint64_t pages = run.length / PAGE_BYTES;
      if (pages > UINT32_MAX) {
        fprintf(stderr, "[fpga-host] H2C run exceeds 32-bit page count\n");
        exit(EXIT_FAILURE);
      }
      const uint32_t header[H2C_AXIS_BYTES / sizeof(uint32_t)] = {htole32(run.is_zero ? TAG_ZERO : TAG_RAW),
                                                                  htole32(static_cast<uint32_t>(pages))};
      append(header, sizeof(header));
      if (run.is_zero)
        zero_bytes += run.length;
      else
        append(image + run.offset, run.length);
      ++runs;
    });
    flush(true);
  } else {
    h2c_write(payload, image_size, true);
    queued = image_size;
  }
#ifdef FPGA_SIM
  printf("[fpga-host] FPGA_SIM H2C queued %" PRIu64 " bytes", queued);
#else
  printf("[fpga-host] H2C queued %" PRIu64 " bytes", queued);
#endif
  if (use_sparse)
    printf(" (sparse: %.1f/%.0fMB, %" PRIu64 " runs, zero=%.0fMB)", queued / double(MiB), total_bytes / double(MiB),
           runs, zero_bytes / double(MiB));
  printf("\n");
  wait_fpga_io_done(HOST_IO_MEM_H2C, use_sparse ? "memory sparse H2C load" : "memory H2C load");
  printf("[fpga-host] H2C load done, elapsed = %ums\n", uptime() - h2c_start);
}
#else
void FpgaXdma::h2c_load_workload(const void *, uint64_t, uint64_t, bool, bool) {
  fprintf(stderr, "[fpga-host] H2C workload support is disabled (CONFIG_USE_XDMA_H2C=0)\n");
}
#endif // CONFIG_USE_XDMA_H2C

// write xdma_bypass memory or xdma_user
void FpgaXdma::device_write(bool is_bypass, const char *workload, uint64_t addr, uint64_t value) {
  (void)workload;
  if (relay) {
    if (is_bypass) {
      fprintf(stderr, "FPGA relay does not support bypass writes\n");
      exit(1);
    }
    relay->write32(addr, value);
    return;
  }
#ifdef FPGA_SIM
  if (is_bypass) {
    fprintf(stderr, "[fpga-host] FPGA_SIM XDMA bypass write is unsupported\n");
    exit(-1);
  }
  if (xdma_sim_axilite_write(static_cast<uint32_t>(addr), static_cast<uint32_t>(value), 0xf) != 0) {
    fprintf(stderr, "[fpga-host] FPGA_SIM AXI-Lite command queue is full, addr=0x%lx value=0x%lx\n", addr, value);
    exit(-1);
  }
  return;
#endif // FPGA_SIM

  uint64_t pg_size = sysconf(_SC_PAGE_SIZE);
  uint64_t size = !is_bypass ? 0x1000 : 0x100000;
  uint64_t aligned_size = (size + 0xffful) & ~0xffful;
  uint64_t base = addr & ~0xffful;
  uint32_t offset = addr & 0xfffu;
  int fd = -1;

  if (base % pg_size != 0) {
    printf("base must be a multiple of system page size\n");
    exit(-1);
  }

  if (is_bypass)
    fd = open(XDMA_BYPASS, O_RDWR | O_SYNC);
  else
    fd = open(XDMA_USER, O_RDWR | O_SYNC);
  if (fd < 0) {
    printf("Failed to open %s\n", is_bypass ? XDMA_BYPASS : XDMA_USER);
    exit(-1);
  }

  void *m_ptr = mmap(nullptr, aligned_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
  if (m_ptr == MAP_FAILED) {
    close(fd);
    printf("failed to mmap\n");
    exit(-1);
  }

  if (is_bypass) {
    if (simMemory->get_img_size() > aligned_size) {
      printf("The loaded workload size exceeds the xdma bypass size");
      exit(-1);
    }
    memcpy(static_cast<char *>(m_ptr) + offset, static_cast<const void *>(simMemory->as_ptr()),
           simMemory->get_img_size());
  } else {
    ((volatile uint32_t *)m_ptr)[offset >> 2] = value;
  }

  munmap(m_ptr, aligned_size);
  close(fd);
}

uint32_t FpgaXdma::device_read(bool is_bypass, uint64_t addr) {
  if (relay) {
    if (is_bypass) {
      fprintf(stderr, "FPGA relay does not support bypass reads\n");
      exit(1);
    }
    return relay->read32(addr);
  }
#ifdef FPGA_SIM
  if (is_bypass) {
    fprintf(stderr, "[fpga-host] FPGA_SIM XDMA bypass read is unsupported\n");
    exit(-1);
  }
  uint32_t data = 0;
  if (xdma_sim_axilite_read(static_cast<uint32_t>(addr), &data) != 0) {
    fprintf(stderr, "[fpga-host] FPGA_SIM AXI-Lite read failed, addr=0x%lx\n", addr);
    exit(-1);
  }
  return data;
#endif // FPGA_SIM

  uint64_t pg_size = sysconf(_SC_PAGE_SIZE);
  uint64_t size = !is_bypass ? 0x1000 : 0x100000;
  uint64_t aligned_size = (size + 0xffful) & ~0xffful;
  uint64_t base = addr & ~0xffful;
  uint32_t offset = addr & 0xfffu;

  if (base % pg_size != 0) {
    printf("base must be a multiple of system page size\n");
    exit(-1);
  }

  int fd = open(is_bypass ? XDMA_BYPASS : XDMA_USER, O_RDWR | O_SYNC);
  if (fd < 0) {
    printf("Failed to open %s\n", is_bypass ? XDMA_BYPASS : XDMA_USER);
    exit(-1);
  }

  void *m_ptr = mmap(nullptr, aligned_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
  if (m_ptr == MAP_FAILED) {
    close(fd);
    printf("failed to mmap\n");
    exit(-1);
  }

  uint32_t value = ((volatile uint32_t *)m_ptr)[offset >> 2];
  munmap(m_ptr, aligned_size);
  close(fd);
  return value;
}

#ifdef USE_THREAD_MEMPOOL
static void xdma_wakeup_handler(int) {}
void FpgaXdma::start_transmit_thread() {
  struct sigaction sa {};
  sa.sa_handler = xdma_wakeup_handler;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGUSR1, &sa, nullptr); // Wake blocking read without SA_RESTART.

  for (int i = 0; i < CONFIG_DMA_CHANNELS; i++) {
    printf("start channel %d \n", i);
    receive_finished[i].store(false);
    receive_thread[i] = std::thread(&FpgaXdma::read_xdma_thread, this, i);
  }
  if (!fork_readers || difftest_refdrive_trace_pending())
    process_thread = std::thread(&FpgaXdma::process_packets, this);
}

void FpgaXdma::stop_thansmit_thread() {
  stop();
  for (int i = 0; i < CONFIG_DMA_CHANNELS; ++i) {
    while (receive_thread[i].joinable() && !receive_finished[i].load(std::memory_order_acquire)) {
      pthread_kill(receive_thread[i].native_handle(), SIGUSR1);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  for (int i = 0; i < CONFIG_DMA_CHANNELS; i++) {
    if (receive_thread[i].joinable())
      receive_thread[i].join();
#ifdef FPGA_SIM
    xdma_sim_close(i);
#else
    if (!relay)
      close(xdma_c2h_fd[i]);
#endif // FPGA_SIM
  }

  if (process_thread.joinable())
    process_thread.join();
#if defined(CONFIG_USE_XDMA_H2C) && !defined(FPGA_SIM)
  if (!relay)
    close(xdma_h2c_fd);
#endif
}

void FpgaXdma::read_xdma_thread(int channel) {
  // XDMA can consume streaming data before returning EINTR without a byte
  // count. Child exits and terminal resizes must not interrupt this read;
  // the supervisor handles them. Keep SIGUSR1 available for stop().
  sigset_t notifications;
  sigemptyset(&notifications);
  sigaddset(&notifications, SIGCHLD);
  sigaddset(&notifications, SIGWINCH);
  const int mask_error = pthread_sigmask(SIG_BLOCK, &notifications, nullptr);
  if (mask_error != 0) {
    fprintf(stderr, "XDMA receiver signal mask failed: %s\n", strerror(mask_error));
    packet_pool->fail();
    running = false;
    receive_finished[channel].store(true, std::memory_order_release);
    return;
  }
  if (use_compressed_pool && relay) {
    std::vector<uint8_t> payload;
#ifdef CONFIG_DIFFTEST_FORK_REF
    std::chrono::steady_clock::time_point timeout_start{};
#endif
    while (running && signal_num == 0) {
      if (packet_pool->aborted())
        break;
      uint32_t ftype = 0;
      uint64_t slab_aux = 0;
      int r = relay->read_raw_slab(channel, ftype, slab_aux, payload);
      if (r < 0 && errno == EINTR)
        continue;
#ifdef CONFIG_DIFFTEST_FORK_REF
      if (r < 0 && errno == ETIMEDOUT && fork_readers && difftest_ref_fork_draining() && running && signal_num == 0) {
        const auto now = std::chrono::steady_clock::now();
        if (timeout_start == std::chrono::steady_clock::time_point{})
          timeout_start = now;
        if (now - timeout_start < std::chrono::minutes(5)) {
          fprintf(stderr, "XDMA C2H idle timeout; retrying while fork checkers drain\n");
          continue;
        }
      }
#endif
      if (r <= 0) {
        if (!running || signal_num != 0)
          break;
        fprintf(stderr, "FPGA relay receive failed or ended in compressed slab stream (r=%d errno=%d)\n", r, errno);
        packet_pool->fail();
        running = false;
        break;
      }
#ifdef CONFIG_DIFFTEST_FORK_REF
      timeout_start = {};
#endif
      if (!packet_pool->write_slab(ftype, slab_aux, payload.data(), static_cast<uint32_t>(payload.size()))) {
        if (packet_pool->aborted())
          running = false;
        break;
      }
    }
    receive_finished[channel].store(true, std::memory_order_release);
    return;
  }
  constexpr size_t packet_bytes = sizeof(FpgaPackgeHead);
  size_t mem_get_idx = 0;
  size_t max_packets = 1; // The first read sets the driver's FIFO packet length.
#ifdef CONFIG_DIFFTEST_FORK_REF
  std::chrono::steady_clock::time_point timeout_start{};
#endif
  while (running && signal_num == 0) {
    size_t contiguous = 1;
    char *mem = packet_pool->get_free_chunk(&mem_get_idx, batch_read ? &contiguous : nullptr);
    if (!mem) {
      if (packet_pool->aborted())
        break;
      std::this_thread::yield();
      continue;
    }
    const size_t requested = std::min(max_packets, contiguous) * packet_bytes;
    // Non-batched reads accumulate short reads before publishing a packet.
    size_t received = 0;
    while (running && signal_num == 0 && received < requested) {
#ifdef FPGA_SIM
      ssize_t size = static_cast<ssize_t>(xdma_sim_read(channel, mem + received, requested - received));
#else
      ssize_t size = relay ? relay->read(channel, mem + received, requested - received)
                           : read(xdma_c2h_fd[channel], mem + received, requested - received);
#endif
      if (batch_read && (!running || signal_num != 0 || packet_pool->aborted()))
        break;
      if (size < 0 && errno == EINTR) {
        if (!running || signal_num != 0)
          break;
#ifndef FPGA_SIM
        if (!relay) {
          // The driver does not report how many bytes it consumed on EINTR.
          // Retrying could silently drop data and publish a misaligned packet.
          fprintf(stderr, "XDMA C2H read interrupted; stream position is unknown\n");
          packet_pool->fail();
          running = false;
          break;
        }
#endif
        continue;
      }
#ifdef CONFIG_DIFFTEST_FORK_REF
      // No more packets are expected once FAST has published its endpoint.
      if (size < 0 && errno == ETIMEDOUT && fork_readers && difftest_ref_fork_draining() && running &&
          signal_num == 0) {
        const auto now = std::chrono::steady_clock::now();
        if (timeout_start == std::chrono::steady_clock::time_point{})
          timeout_start = now;
        if (now - timeout_start < std::chrono::minutes(5)) {
          fprintf(stderr, "XDMA C2H idle timeout; retrying while fork checkers drain\n");
          continue;
        }
      }
#endif
      if (size <= 0 || (batch_read && (static_cast<size_t>(size) > requested || size % packet_bytes != 0))) {
        if (!running || signal_num != 0)
          break;
        fprintf(stderr, "XDMA receive failed or ended inside a packet\n");
        packet_pool->fail();
        running = false;
        break;
      }
      received += size;
#ifdef CONFIG_DIFFTEST_FORK_REF
      timeout_start = {};
#endif
      if (batch_read)
        break; // A short return of complete packets is normal for the FIFO.
    }
    if (!running || signal_num != 0 || (batch_read ? received == 0 : received != packet_bytes))
      break;
    for (size_t i = 0; i < received / packet_bytes; ++i) {
      if (batch_read && (!running || signal_num != 0 || packet_pool->aborted()))
        break;
      if (!packet_pool->write_free_chunk(mem[i * packet_bytes], mem_get_idx + i)) {
        fprintf(stderr, "XDMA pool publication failed\n");
        packet_pool->fail();
        running = false;
        break;
      }
    }
    if (batch_read)
      max_packets = 32;
  }
  receive_finished[channel].store(true, std::memory_order_release);
}

void FpgaXdma::process_packets() {
  const bool poll_callbacks = !fork_readers || !difftest_refdrive_trace_pending();
  running = true;
  auto abort = [this, poll_callbacks] {
    if (!poll_callbacks)
      running = false;
    else if (packet_abort)
      packet_abort();
  };
  if (use_compressed_pool && relay) {
    auto decoder = relay->create_slab_decoder();
    std::vector<uint8_t> slab_beats;
    while (running && signal_num == 0) {
      if (packet_pool->aborted()) {
        abort();
        return;
      }
      MemoryIdxPool::SlabView sv;
      if (!packet_pool->read_slab(sv)) {
        if (fork_readers && poll_callbacks && packet_idle && packet_idle()) {
          abort();
          return;
        }
        std::this_thread::yield();
        continue;
      }
      if (!decoder->decode_to_beats(sv.frame_type, sv.aux, sv.payload, sv.payload_bytes, slab_beats)) {
        fprintf(stderr, "XDMA compressed slab decode failed (type=%u errno=%d)\n", sv.frame_type, errno);
        packet_pool->fail();
        abort();
        return;
      }
      // Advance shared ring cursor before feeding beats so any mid-slab fork()
      // inherits slab_beats via CoW and pins its reader cursor at the next slab.
      packet_pool->advance_slab(sv.aligned_size);
      const size_t n_beats = slab_beats.size() / CONFIG_DIFFTEST_BATCH_BYTELEN;
      for (size_t b = 0; b < n_beats && running && signal_num == 0; ++b) {
        if (packet_pool->aborted()) {
          abort();
          return;
        }
        v_difftest_Batch(slab_beats.data() + b * CONFIG_DIFFTEST_BATCH_BYTELEN);
        if (((b + 1) % DMA_PACKGE_NUM) == 0 && fork_readers && poll_callbacks && packet_idle && packet_idle()) {
          abort();
          return;
        }
      }
      if (running && signal_num == 0 && (n_beats % DMA_PACKGE_NUM) != 0 && fork_readers && poll_callbacks &&
          packet_idle && packet_idle()) {
        abort();
        return;
      }
    }
    return;
  }
  uint8_t recv_count = 0;
  while (running && signal_num == 0) {
    if (packet_pool->aborted()) {
      abort();
      return;
    }
    auto *packet = reinterpret_cast<FpgaPackgeHead *>(packet_pool->read_busy_chunk());
    if (!packet) {
      if (fork_readers && poll_callbacks && packet_idle && packet_idle()) {
        abort();
        return;
      }
      std::this_thread::yield();
      continue;
    }
    if (packet->diff_packge[0].packge_idx != recv_count++) {
      fprintf(stderr, "XDMA packet sequence mismatch\n");
      packet_pool->fail();
      abort();
      return;
    }
    for (size_t i = 0; i < DMA_PACKGE_NUM; ++i) {
      if (!dma_packet_is_padding(packet->diff_packge[i]))
        v_difftest_Batch(packet->diff_packge[i].diff_packge);
    }
    packet_pool->set_free_chunk();
    if (fork_readers && poll_callbacks && packet_idle && packet_idle()) {
      abort();
      return;
    }
  }
}

#else // !USE_THREAD_MEMPOOL

void *posix_memalignd_malloc(size_t size) {
  void *ptr = nullptr;
  int ret = posix_memalign(&ptr, 4096, size);
  if (ret != 0) {
    perror("posix_memalign failed");
    return nullptr;
  }
  return ptr;
}
void FpgaXdma::read_and_process() {
  printf("start channel 0\n");
  FpgaPackgeHead *packge = (FpgaPackgeHead *)posix_memalignd_malloc(sizeof(FpgaPackgeHead));
  memset(packge, 0, sizeof(FpgaPackgeHead));
  while (running && signal_num == 0) {
#ifdef FPGA_SIM
    ssize_t size = static_cast<ssize_t>(xdma_sim_read(0, (char *)packge, sizeof(FpgaPackgeHead)));
#else
    ssize_t size =
        relay ? relay->read(0, packge, sizeof(FpgaPackgeHead)) : read(xdma_c2h_fd[0], packge, sizeof(FpgaPackgeHead));
#endif // FPGA_SIM
    if (relay && size > 0 && static_cast<size_t>(size) < sizeof(FpgaPackgeHead)) {
      size_t received = size;
      while (running && signal_num == 0 && received < sizeof(FpgaPackgeHead)) {
        ssize_t n = relay->read(0, reinterpret_cast<char *>(packge) + received, sizeof(FpgaPackgeHead) - received);
        if (n < 0 && errno == EINTR)
          continue;
        if (n <= 0)
          break;
        received += n;
      }
      if (received != sizeof(FpgaPackgeHead)) {
        fprintf(stderr, "FPGA relay receive failed or ended inside a packet\n");
        running = false;
        break;
      }
    }
    if (size <= 0) {
      if (relay) {
        fprintf(stderr, "FPGA relay receive failed or ended inside a packet\n");
        running = false;
        break;
      }
      if (signal_num != 0 || (size < 0 && errno == EINTR)) {
        break;
      }
      continue;
    }
    for (size_t i = 0; i < DMA_PACKGE_NUM; i++) {
      if (!dma_packet_is_padding(packge->diff_packge[i]))
        v_difftest_Batch(packge->diff_packge[i].diff_packge);
    }
  }
  free(packge);
}
#endif // USE_THREAD_MEMPOOL
