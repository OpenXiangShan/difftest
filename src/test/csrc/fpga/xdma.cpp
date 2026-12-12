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
#ifndef FPGA_SIM
#include "wire.h"
#endif
#include <algorithm>
#include <chrono>
#include <cstring>
#include <errno.h>
#include <execinfo.h>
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

void signal_handler(int sig) {
  void *array[20];
  size_t size;
  size = backtrace(array, 20);

  fprintf(stderr, "Error: signal %d:\n", sig);
  backtrace_symbols_fd(array, size, STDERR_FILENO);
  exit(1);
}

template <typename Func, typename Obj, typename... Args> void thread_wrapper(Func func, Obj obj, Args... args) {
  signal(SIGSEGV, signal_handler);
  (obj->*func)(args...);
}

FpgaXdma::FpgaXdma(bool fork_readers, size_t pool_slots, bool batch_read) {
#ifndef FPGA_SIM
  if (XdmaRelayClient::enabled()) {
    if (batch_read) {
      fprintf(stderr, "[fpga-host] --xdma-batch-read requires local XDMA\n");
      exit(EXIT_FAILURE);
    }
    relay = std::make_unique<XdmaRelayClient>(sizeof(FpgaPackgeHead), CONFIG_DMA_CHANNELS);
  }
#endif

#ifdef USE_THREAD_MEMPOOL
  this->fork_readers = fork_readers;
  this->batch_read = batch_read;
  const size_t nominal_slots = fork_readers ? pool_slots : NUM_BLOCKS;
#ifndef FPGA_SIM
  use_compressed_pool = relay && (CONFIG_DMA_CHANNELS <= 1) && (DMA_PACKGE_NUM == 8) &&
                        (CONFIG_DIFFTEST_BATCH_BYTELEN == 64) && (sizeof(FpgaPackgeHead) == 768) &&
                        XdmaRelayClient::compressed_pool_enabled();
#endif
  if (use_compressed_pool) {
    const size_t ring_bytes = XdmaRelayClient::compressed_pool_bytes(nominal_slots);
    packet_pool = std::make_unique<MemoryIdxPool>(sizeof(FpgaPackgeHead), nominal_slots, ring_bytes);
    printf("[fpga-host] CompressedSlabPool enabled: %zu MiB ring (vs %.1f MiB raw 768B pool)\n", ring_bytes >> 20,
           (nominal_slots * sizeof(FpgaPackgeHead)) / (1024.0 * 1024.0));
  } else {
    packet_pool = std::make_unique<MemoryIdxPool>(sizeof(FpgaPackgeHead), nominal_slots);
  }
  if (fork_readers)
    g_packet_pool = packet_pool.get();
#endif

#ifndef FPGA_SIM
  if (relay)
    return;
#endif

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
  xdma_sim_axilite_close(true);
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
      fprintf(stderr, "[fpga-host] %s failed: address range exceeds FPGA AXI address width\n", tag);
      exit(1);
    }
    usleep(1000);
  }
  fprintf(stderr, "[fpga-host] timeout waiting for %s\n", tag);
  exit(1);
}

#ifdef CONFIG_USE_XDMA_H2C
void FpgaXdma::h2c_load_workload(const void *payload, uint64_t size) {
  if (payload == nullptr) {
    fprintf(stderr, "[fpga-host] H2C load requires mmap-backed memory image\n");
    exit(-1);
  }
  if (size == 0) {
    fprintf(stderr, "[fpga-host] H2C workload size must be non-zero\n");
    exit(-1);
  }

#ifdef FPGA_SIM
  uint64_t offset = 0;
  while (offset < size) {
    size_t beatBytes = std::min<uint64_t>(H2C_AXIS_BYTES, size - offset);
    char beat[H2C_AXIS_BYTES] = {};
    memcpy(beat, reinterpret_cast<const uint8_t *>(payload) + offset, beatBytes);
    uint64_t tkeep = beatBytes == H2C_AXIS_BYTES ? UINT64_MAX : ((1ULL << beatBytes) - 1);
    if (xdma_sim_h2c_write(0, beat, tkeep, offset + beatBytes >= size, sizeof(beat)) != (int)sizeof(beat)) {
      fprintf(stderr, "[fpga-host] FPGA_SIM H2C shared-memory write failed\n");
      exit(-1);
    }
    offset += beatBytes;
  }
  printf("[fpga-host] FPGA_SIM H2C queued %" PRIu64 " bytes\n", size);
#else
  const char *buf = reinterpret_cast<const char *>(payload);
  uint64_t offset = 0;
  while (offset < size) {
    uint64_t remaining = size - offset;
    size_t request = std::min<uint64_t>(64ull * 1024ull * 1024ull, remaining); // 64MB per XDMA transfer
    ssize_t written = relay ? relay->write(buf + offset, request) : write(xdma_h2c_fd, buf + offset, request);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      perror("[fpga-host] XDMA H2C write failed");
      exit(-1);
    }
    if (written == 0) {
      fprintf(stderr, "[fpga-host] XDMA H2C zero write at offset=%" PRIu64 "\n", offset);
      exit(-1);
    }
    offset += written;
  }
  printf("[fpga-host] XDMA H2C queued %" PRIu64 " bytes\n", size);
#endif // FPGA_SIM
}
#else
void FpgaXdma::h2c_load_workload(const void *payload, uint64_t size) {
  (void)payload;
  (void)size;
  fprintf(stderr, "[fpga-host] XDMA H2C workload support is disabled (CONFIG_USE_XDMA_H2C=0)\n");
}
#endif // CONFIG_USE_XDMA_H2C

// write xdma_bypass memory or xdma_user
void FpgaXdma::device_write(bool is_bypass, const char *workload, uint64_t addr, uint64_t value) {
  (void)workload;
  if (relay) {
    if (is_bypass) {
      fprintf(stderr, "XDMA relay does not support bypass writes\n");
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
      fprintf(stderr, "XDMA relay does not support bypass reads\n");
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
    receive_thread[i] = std::thread(thread_wrapper<decltype(&FpgaXdma::read_xdma_thread), FpgaXdma *, int>,
                                    &FpgaXdma::read_xdma_thread, this, i);
  }
  if (!fork_readers || difftest_refdrive_trace_pending())
    process_thread =
        std::thread(thread_wrapper<decltype(&FpgaXdma::process_packets), FpgaXdma *>, &FpgaXdma::process_packets, this);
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
#ifndef FPGA_SIM
  if (use_compressed_pool && relay) {
    uint8_t expected_idx = 0;
    std::vector<uint8_t> payload;
#ifdef CONFIG_DIFFTEST_FORK_REF
    std::chrono::steady_clock::time_point timeout_start{};
#endif
    while (running && signal_num == 0) {
      if (packet_pool->aborted())
        break;
      uint32_t ftype = 0, wire_aux = 0;
      int r = relay->read_raw_slab(channel, ftype, wire_aux, payload);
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
        fprintf(stderr, "XDMA receive failed or ended in compressed slab stream (r=%d errno=%d)\n", r, errno);
        packet_pool->fail();
        running = false;
        break;
      }

      uint64_t slab_aux = wire_aux;
      bool valid = false;
      if (ftype == xdma_relay::FRAME_MASK32) {
        if (payload.size() >= 20) {
          uint32_t npkts = xdma_relay::get_le32(payload.data());
          if (npkts >= 1 && npkts <= xdma_relay::MAX_FRAME_PKTS && static_cast<uint8_t>(wire_aux) == expected_idx) {
            expected_idx = static_cast<uint8_t>(expected_idx + npkts);
            valid = true;
          }
        }
      } else if (ftype == xdma_relay::FRAME_RAW) {
        size_t raw_sz = (wire_aux > 0) ? static_cast<size_t>(wire_aux) : payload.size();
        if (raw_sz > 0 && raw_sz <= xdma_relay::MAX_BLOCK && (raw_sz % 768) == 0) {
          slab_aux = static_cast<uint64_t>(wire_aux) | (static_cast<uint64_t>(expected_idx) << 32);
          expected_idx = static_cast<uint8_t>(expected_idx + raw_sz / 768);
          valid = true;
        }
      }
      if (!valid) {
        fprintf(stderr, "XDMA invalid compressed slab frame (type=%u aux=%u len=%zu expected_idx=%u)\n", ftype,
                wire_aux, payload.size(), expected_idx);
        packet_pool->fail();
        running = false;
        break;
      }
      if (!packet_pool->write_slab(ftype, slab_aux, payload.data(), static_cast<uint32_t>(payload.size()))) {
        if (packet_pool->aborted())
          running = false;
        break;
      }
    }
    receive_finished[channel].store(true, std::memory_order_release);
    return;
  }
#endif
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
#ifndef FPGA_SIM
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
      const size_t n_beats = slab_beats.size() / 64;
      for (size_t b = 0; b < n_beats && running && signal_num == 0; ++b) {
        if (packet_pool->aborted()) {
          abort();
          return;
        }
        v_difftest_Batch(slab_beats.data() + b * 64);
        if (((b + 1) & 7u) == 0 && fork_readers && poll_callbacks && packet_idle && packet_idle()) {
          abort();
          return;
        }
      }
      if (fork_readers && poll_callbacks && packet_idle && packet_idle()) {
        abort();
        return;
      }
    }
    return;
  }
#endif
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
        fprintf(stderr, "XDMA relay receive failed or ended inside a packet\n");
        running = false;
        break;
      }
    }
    if (size <= 0) {
      if (relay) {
        fprintf(stderr, "XDMA relay receive failed or ended inside a packet\n");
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
