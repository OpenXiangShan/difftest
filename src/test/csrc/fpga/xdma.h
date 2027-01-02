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
#ifndef __XDMA_H__
#define __XDMA_H__

#include "common.h"
#include "diffstate.h"
#include "fpga_transport.h"
#include "host/fpga_relay.h"
#include "mpool.h"
#include <atomic>
#include <memory>
#include <queue>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/shm.h>
#include <thread>
#include <unistd.h>
#include <vector>
#ifdef FPGA_SIM
#include "xdma_sim.h"
#endif // FPGA_SIM

#define HOST_IO_CFG_RESET        0x0
#define HOST_IO_RESET            0x4
#define HOST_IO_LINK_ENABLE      0x8
#define HOST_IO_ILA_TRIGGER      0xc
#define HOST_IO_SQUASH_ENABLE    0x10
#define HOST_IO_SQUASH_MAX_FUSED 0x14
#define HOST_IO_SEED             0x18
#define HOST_IO_RAM_SIZE_MB      0x1c
#define HOST_IO_MEM_INIT         0x20
#define HOST_IO_MEM_CPU          0x24
#define HOST_IO_MEM_H2C          0x28
#define HOST_IO_H2C_SIZE_MB      0x2c
#define HOST_IO_CPU_AXI_DELAY    0x30
#define HOST_IO_ILA_BASE_LO      0x34
#define HOST_IO_ILA_BASE_HI      0x38
#define HOST_IO_ILA_SIZE         0x3c

#define HOST_IO_MEM_H2C_ENABLE     (1u << 0)
#define HOST_IO_MEM_H2C_SPARSE     (1u << 2)
#define HOST_IO_MEM_H2C_CAP_SPARSE (1u << 31)

#define DMA_PACKGE_NUM 8
// DMA_PADDING (packge_idx(1) + difftest_data) send width to be calculated by mod up
#define DMA_PACKGE_LEN (CONFIG_DIFFTEST_BATCH_BYTELEN + 1)
#define DMA_PACKGE_ALIGNED                                                                    \
  ((DMA_PACKGE_LEN + CONFIG_DIFFTEST_HOST_AXIS_BYTES - 1) / CONFIG_DIFFTEST_HOST_AXIS_BYTES * \
   CONFIG_DIFFTEST_HOST_AXIS_BYTES)
#define DMA_PACKGE_PADDING (DMA_PACKGE_ALIGNED - DMA_PACKGE_LEN)

typedef struct __attribute__((packed)) {
  uint8_t packge_idx; // idx of header packet is valid and idx of intermediate data is placeholder
  uint8_t diff_packge[CONFIG_DIFFTEST_BATCH_BYTELEN];
#if (DMA_PACKGE_PADDING > 0)
  uint8_t padding[DMA_PACKGE_PADDING];
#endif
} DmaDiffPackge;

typedef struct __attribute__((packed)) {
  DmaDiffPackge diff_packge[DMA_PACKGE_NUM];
} FpgaPackgeHead;

inline bool dma_packet_is_padding(const DmaDiffPackge &packet) {
#if (DMA_PACKGE_PADDING > 0)
  if (packet.padding[0] > 1) {
    fprintf(stderr, "XDMA invalid transport padding flag: %u\n", packet.padding[0]);
    abort();
  }
  return packet.padding[0] == 1;
#else
  return false;
#endif
}

class FpgaXdma : public FpgaTransport {
public:
  FpgaXdma(bool fork_readers = false, size_t pool_slots = NUM_BLOCKS, bool batch_read = false);
  ~FpgaXdma();

#ifdef USE_THREAD_MEMPOOL
  // Consume published packets and deliver decoded batches through v_difftest_Batch.
  void process_packets();
  void set_packet_callbacks(bool (*idle)(), void (*abort)()) {
    packet_idle = idle;
    packet_abort = abort;
  }
#endif

  void start(bool enable_diff) override {
    running = true;
    if (enable_diff == false) {
      while (signal_num == 0) {
        usleep(10000);
      }
      running = false;
    } else {
#ifdef USE_THREAD_MEMPOOL
      start_transmit_thread();
      while (running && signal_num == 0) {
        if (packet_idle && packet_idle())
          break;
        usleep(1000);
      }
      running = false;
      stop_thansmit_thread();
#else
      read_and_process();
#endif // USE_THREAD_MEMPOOL
    }
  }

  void stop() override {
    running = false;
    if (relay)
      relay->stop();
#ifdef USE_THREAD_MEMPOOL
    if (packet_pool)
      packet_pool->stop_waiting();
#endif // USE_THREAD_MEMPOOL
  }

  bool finish_stream() override {
    return relay ? relay->finish_stream() : true;
  }

  void fpga_io(uint64_t address, uint32_t value) override {
    device_write(false, nullptr, address, value);
  }

  void fpga_io(uint64_t address, bool enable) {
    fpga_io(address, enable ? 1u : 0u);
  }

  uint32_t fpga_io_read(uint64_t address) override {
    return device_read(false, address);
  }

  void init_memory(uint64_t ram_size, uint32_t seed) override;
  void h2c_load_workload(const void *payload, uint64_t image_size, uint64_t ram_size, bool random_mem,
                         bool allow_sparse = true) override;

private:
  // Main and parser stop this pipeline; receivers observe the same flag.
  std::atomic<bool> running{false};
  std::unique_ptr<FpgaRelayClient> relay;
  int xdma_c2h_fd[CONFIG_DMA_CHANNELS]{};
#ifdef CONFIG_USE_XDMA_H2C
  int xdma_h2c_fd;
#endif

  void device_write(bool is_bypass, const char *workload, uint64_t addr, uint64_t value);
  uint32_t device_read(bool is_bypass, uint64_t addr);
  void wait_fpga_io_done(uint64_t address, const char *tag);
  void h2c_write(const void *data, size_t len, bool is_last);

#ifdef USE_THREAD_MEMPOOL
  bool (*packet_idle)() = nullptr;
  void (*packet_abort)() = nullptr;
  std::unique_ptr<MemoryIdxPool> packet_pool;
  bool fork_readers = false;
  bool batch_read = false;
  bool use_compressed_pool = false;
  std::atomic<bool> receive_finished[CONFIG_DMA_CHANNELS]{};
  std::thread receive_thread[CONFIG_DMA_CHANNELS];
  std::thread process_thread;
  // thread api
  void start_transmit_thread();
  void stop_thansmit_thread();
  void read_xdma_thread(int channel);
#else
  void read_and_process();
#endif // USE_THREAD_MEMPOOL
};

#endif
