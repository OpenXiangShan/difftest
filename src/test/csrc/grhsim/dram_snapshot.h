// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "cosimulation.h"
#include "ram.h"
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>
#include <zlib.h>

// Owned by common/ram.cpp. dramsim3_finish() deletes the active controller.
extern CoDRAMsim3 *dram;

class GrhsimDramSnapshot {
  struct Event {
    uint64_t tick;
    uint64_t address;
    uint32_t id;
    uint32_t kind; // 0/1 read/write request, 2/3 read/write response
  };

  // Install only for capture. Keep the original DPI calls and their ordering.
  struct Recorder final : CoDRAMsim3 {
    std::unique_ptr<CoDRAMsim3> controller;
    std::vector<Event> events;

    explicit Recorder(CoDRAMsim3 *inner) : controller(inner) {
      dram_clock = controller->get_clock_ticks();
    }

    void tick() override {
      controller->tick();
      dram_clock = controller->get_clock_ticks();
    }

    bool will_accept(uint64_t address, bool write) override {
      return controller->will_accept(address, write);
    }

    bool add_request(const CoDRAMRequest *req) override {
      if (!controller->add_request(req))
        return false;
      auto meta = static_cast<const dramsim3_meta *>(req->meta);
      events.push_back({dram_clock, req->address, meta->id, unsigned(req->is_write)});
      return true;
    }

    CoDRAMResponse *record(CoDRAMResponse *response, bool write) {
      if (response) {
        auto meta = static_cast<const dramsim3_meta *>(response->req->meta);
        events.push_back({dram_clock, 0, meta->id, 2u + write});
      }
      return response;
    }

    CoDRAMResponse *check_read_response() override {
      return record(controller->check_read_response(), false);
    }

    CoDRAMResponse *check_write_response() override {
      return record(controller->check_write_response(), true);
    }
  };

  Recorder *recorder = nullptr;
  uint32_t config_id = 0;

public:
  GrhsimDramSnapshot() = default;
  GrhsimDramSnapshot(const GrhsimDramSnapshot &) = delete;
  GrhsimDramSnapshot &operator=(const GrhsimDramSnapshot &) = delete;
  ~GrhsimDramSnapshot() {
    stop();
  }

  void init(const char *config_file, bool capture) {
    if (!dram || recorder)
      throw std::runtime_error("Snapshot requires initialized DRAMsim3");
    std::ifstream file(config_file ? config_file : DRAMSIM3_CONFIG, std::ios::binary);
    unsigned char bytes[4096];
    config_id = 0;
    while (file) {
      file.read(reinterpret_cast<char *>(bytes), sizeof(bytes));
      config_id = crc32(config_id, bytes, file.gcount());
    }
    if (!file.eof() || file.bad())
      throw std::runtime_error("Cannot read DRAMsim3 snapshot config");
    if (capture)
      dram = recorder = new Recorder(dram);
  }

  void stop() {
    // MmapMemory may already have destroyed the recorder and its controller.
    if (dram && dram == recorder) {
      dram = recorder->controller.release();
      delete recorder;
    }
    recorder = nullptr;
  }

  void save(const std::function<void(void *, size_t)> &write) {
    if (!dram || dram != recorder)
      throw std::logic_error("DRAMsim3 snapshot was not enabled");
    uint64_t ticks = dram->get_clock_ticks();
    uint64_t count = recorder->events.size();
    write(&config_id, sizeof(config_id));
    write(&ticks, sizeof(ticks));
    write(&count, sizeof(count));
    if (count)
      write(recorder->events.data(), count * sizeof(Event));
  }

  // Replay through DPI so a subsequent checkpoint includes the full history.
  void load(const std::function<void(void *, size_t)> &read) {
    uint32_t config;
    uint64_t ticks, count;
    read(&config, sizeof(config));
    read(&ticks, sizeof(ticks));
    read(&count, sizeof(count));
    if (config != config_id || !dram || dram->get_clock_ticks() ||
        (recorder && (dram != recorder || !recorder->events.empty())))
      throw std::runtime_error("Incompatible DRAMsim3 snapshot or nonempty controller");
    auto advance = [&](uint64_t to) {
      if (to < dram->get_clock_ticks() || to > ticks)
        throw std::runtime_error("Invalid DRAMsim3 snapshot tick");
      while (dram->get_clock_ticks() < to)
        dramsim3_step();
    };
    for (uint64_t i = 0; i < count; ++i) {
      Event event;
      read(&event, sizeof(event));
      advance(event.tick);
      const bool write = event.kind & 1;
      if (event.kind > 3 || (event.kind < 2 ? !memory_request(event.address, event.id, write)
                                            : memory_response(write) != (event.id | (1ULL << 32))))
        throw std::runtime_error("DRAMsim3 snapshot replay diverged");
    }
    advance(ticks);
    std::cout << "Restored DRAMsim3 at tick " << ticks << " from " << count << " events\n";
  }
};
