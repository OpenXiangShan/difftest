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
#ifndef __FPGA_RELAY_CLIENT_H__
#define __FPGA_RELAY_CLIENT_H__
#include <cstdint>
#include <memory>
#include <mutex>
#include <sys/types.h>
#include <vector>

class FpgaRelaySlabDecoder {
public:
  FpgaRelaySlabDecoder();
  ~FpgaRelaySlabDecoder();
  FpgaRelaySlabDecoder(const FpgaRelaySlabDecoder &) = delete;
  FpgaRelaySlabDecoder &operator=(const FpgaRelaySlabDecoder &) = delete;

  // Decode one self-contained relay slab directly into contiguous DifftestBatch beats.
  bool decode_to_beats(uint32_t frame_type, uint64_t aux, const uint8_t *payload, uint32_t payload_bytes,
                       std::vector<uint8_t> &beats_out);

private:
  friend class FpgaRelayClient;
  struct Impl;
  std::unique_ptr<Impl> impl;
};

class FpgaRelayClient {
public:
  static bool enabled();
  static bool compressed_pool_enabled();
  static size_t compressed_pool_bytes(size_t default_slots);
  FpgaRelayClient(size_t packet_bytes, unsigned channels);
  ~FpgaRelayClient();
  ssize_t read(unsigned channel, void *buffer, size_t size);
  // Passthrough read: receives and validates one self-contained wire frame without decompressing.
  // Returns 1 on valid frame, 0 on clean EOF, -1 on error (errno=ETIMEDOUT is retryable).
  int read_raw_slab(unsigned channel, uint32_t &frame_type, uint64_t &slab_aux, std::vector<uint8_t> &payload);
  std::unique_ptr<FpgaRelaySlabDecoder> create_slab_decoder() const;
  ssize_t write(const void *buffer, size_t size);
  uint32_t read32(uint64_t address);
  void write32(uint64_t address, uint32_t value);
  void stop();

private:
  struct Impl;
  pid_t owner;
  int control = -1;
  std::vector<int> streams;
  std::vector<uint8_t> started;
  std::vector<size_t> offset;
  std::mutex commands;
  std::unique_ptr<Impl> impl;
};
#endif
