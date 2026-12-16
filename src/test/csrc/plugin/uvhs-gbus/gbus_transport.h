#ifndef FPGA_GBUS_TRANSPORT_H
#define FPGA_GBUS_TRANSPORT_H

#include "fpga_transport.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// GBus DiffTest transport for the dual-slot URAM C2H DMA endpoint and
// AXI3->AXIS H2C workload loader.
//
// Each C2H slot is a 522,272-byte object (32-byte little-endian SLT1 header +
// up to 960 x 544-byte Z16 wire frames) mapped at APERTURE + (seq & 1) *
// 0x80000.  The receiver preposts one synchronous SDK file DMA read per
// expected sequence without steady-state status polling; RTL holds AR up to its
// bounded timeout until that slot publishes.
enum class GbusSlotDmaStatus {
  Ok,
  SdkError,
  CreateError,
  FileOpenError,
  ShortFile,
  ReadError,
};

class GbusTransport final : public FpgaTransport {
public:
  GbusTransport();
  ~GbusTransport() override;

  void start(bool enable_diff) override;
  void stop() override;
  void fpga_io(uint64_t address, uint32_t value) override;
  uint32_t fpga_io_read(uint64_t address) override;
  void wait_fpga_io_done(uint64_t address, const char *tag) override;
  void h2c_load_workload(const void *payload, uint64_t size) override;
  // The C2H slot aperture lives in the reserved top 1 MiB of GBus port 0,
  // outside guest DRAM, so guest RAM never overlaps C2H storage.
  void validate_guest_ram(uint64_t, uint64_t) const {}

private:
  bool try_reg_read(uint64_t offset, uint32_t &out);
  bool try_reg_write(uint64_t offset, uint32_t value);
  uint32_t c2h_reg_read(uint64_t offset);
  [[noreturn]] void fail_and_exit(const char *message);
  void fail_io_or_exit(const char *message);
  void record_async_failure(const char *message);
  bool on_dispatch_thread() const;

  void c2h_probe();
  void c2h_drain_slots();
  bool c2h_arm_slot_capture(unsigned &attempts, uint32_t &ctrl, uint32_t &status);
  bool c2h_validate_slot_frames(const uint8_t *slot_data, uint32_t expected_seq, uint32_t valid_frames,
                                uint8_t &frame_seq);
  void c2h_log_slot_progress(uint64_t elapsed_ms, uint32_t valid_frames);
  void c2h_slot_receiver();
  GbusSlotDmaStatus c2h_slot_dma_read(uint64_t offset, uint32_t bytes, std::vector<uint8_t> &out);
  bool c2h_slot_diagnostics(uint32_t &status, uint32_t &pending, uint32_t &next_seq, uint32_t &prod_seq);
  void c2h_slot_cleanup_dma_file();

  struct DispatchBlock {
    uint32_t slot_seq = 0;
    std::vector<uint8_t> bytes;
  };

  bool c2h_submit_batch(uint32_t slot_seq, std::vector<uint8_t> &&payload);
  void c2h_dispatch_range(uint32_t slot_seq, const uint8_t *packet, size_t packet_size);
  void c2h_dispatch_worker();
  void c2h_finish_dispatch();

  std::string host_;
  uint8_t board_ = 0;
  uint8_t fpga_ = 2;
  bool timing_ = false;
  bool initialized_ = false;

  std::atomic<bool> running_{false};
  std::atomic<bool> c2h_slot_failed_{false};
  std::mutex fatal_error_mutex_;
  std::string fatal_error_;

  std::string c2h_slot_dma_dir_;
  std::string c2h_slot_dma_path_;
  uint64_t c2h_slot_count_ = 0;
  uint32_t c2h_expected_next_seq_ = 0;
  uint64_t c2h_slot_frames_ = 0;
  uint64_t c2h_slot_valid_bytes_ = 0;
  uint64_t c2h_slot_wire_bytes_ = 0;
  uint64_t c2h_slot_padding_bytes_ = 0;
  uint64_t c2h_reg_calls_ = 0;
  uint64_t c2h_reg_us_ = 0;
  uint64_t c2h_write_calls_ = 0;
  uint64_t c2h_write_us_ = 0;
  uint64_t c2h_dma_calls_ = 0;
  uint64_t c2h_dma_us_ = 0;

  std::thread c2h_dispatch_thread_;
  std::mutex c2h_dispatch_mutex_;
  std::condition_variable c2h_dispatch_cv_;
  std::deque<DispatchBlock> c2h_dispatch_queue_;
  bool c2h_dispatch_stop_ = false;
  // libuvgbus serializes socket transactions per process.  All SDK calls
  // (including fpga_io from the dispatch thread on traps/ILA updates) share
  // this lock.  Recursive because fpga_io performs an ordering readback.
  std::recursive_mutex runtime_mutex_;
  std::atomic<uint64_t> c2h_dispatch_us_{0};
};

#endif
