/***************************************************************************************
* Copyright (c) 2025 Institute of Computing Technology, Chinese Academy of Sciences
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

#include "emu.h"
#if WOLVRIX_GRHSIM_SNAPSHOT
#ifndef CONFIG_NO_DIFFTEST
#include "difftest.h"
#include "goldenmem.h"
#endif
#include "flash.h"
#include "ram.h"
#include "sdcard.h"
#ifdef WITH_DRAMSIM3
#include "dram_snapshot.h"
#endif
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <dlfcn.h>
#include <fstream>
#include <linux/fs.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <type_traits>
#include <zlib.h>

namespace {
// A snapshot is a stream of length-prefixed zlib blocks. Keep only compressed
// bytes in the two rolling slots, even when guest, reference and golden RAM
// are much larger. Each block has its own checksum.
constexpr size_t block_size = 1 << 20;
constexpr char magic[] = "GRHSIM-DIFFTEST-v6";
using Transfer = std::function<void(void *, size_t)>;

// These are local checkpoints of a specific emulator and NEMU build.
using FileIdentity = std::array<uint64_t, 2>;

struct stat regular_input(const char *path) {
  struct stat info{};
  if (stat(path, &info) || !S_ISREG(info.st_mode))
    throw std::runtime_error(std::string("GRHSIM snapshot input must be a regular file: ") + path);
  return info;
}

FileIdentity identity(const char *path, struct stat *source = nullptr) {
  auto info = regular_input(path);
  if (source)
    *source = info;
  std::ifstream input(path, std::ios::binary);
  FileIdentity result{};
  unsigned char buffer[65536];
  while (input) {
    input.read(reinterpret_cast<char *>(buffer), sizeof(buffer));
    result[0] += input.gcount();
    result[1] = crc32(result[1], buffer, input.gcount());
  }
  if (!input.eof() || input.bad() || !result[0])
    throw std::runtime_error("Cannot identify GRHSIM snapshot input");
  return result;
}

#ifndef CONFIG_NO_DIFFTEST
const char *reference_path(const RefProxy &proxy) {
  Dl_info info{};
  if (!dladdr(reinterpret_cast<void *>(proxy.ref_regcpy), &info) || !info.dli_fname)
    throw std::runtime_error("Cannot identify NEMU library");
  return info.dli_fname;
}

// Use only the already loaded single-core reference. Keep the private NEMU
// ABI and symbol lookups out of the shared reference proxy.
struct NemuSymbols {
  struct Release {
    void operator()(void *handle) const { dlclose(handle); }
  };
  std::unique_ptr<void, Release> handle;

  explicit NemuSymbols(const RefProxy &proxy) : handle(dlopen(reference_path(proxy), RTLD_NOLOAD | RTLD_LAZY)) {
    if (!handle || dlsym(handle.get(), "difftest_regcpy") != reinterpret_cast<void *>(proxy.ref_regcpy))
      throw std::runtime_error("Cannot locate the active NEMU instance");
  }

  template <typename T> T symbol(const char *name) const {
    auto address = dlsym(handle.get(), name);
    if (!address)
      throw std::runtime_error(std::string("Missing NEMU snapshot symbol ") + name);
    return reinterpret_cast<T>(address);
  }
};
#endif

void snapshot_identity(const Transfer &transfer, const FileIdentity &guest_image) {
  const auto binary = identity("/proc/self/exe");
  FileIdentity reference{};
#ifndef CONFIG_NO_DIFFTEST
  if (auto proxy = difftest[0]->proxy) {
    reference = identity(reference_path(*proxy));
    // The private NEMU store event ABI below belongs to ready-to-run 05f8ea68.
    if (reference != FileIdentity{1511392, 0xb37b8dce})
      throw std::runtime_error("GRHSIM snapshots require the NEMU library from ready-to-run 05f8ea68");
  }
#endif
  const std::array<uint64_t, 10> expected{
    binary[0],
    binary[1],
    reference[0],
    reference[1],
    guest_image[0],
    guest_image[1],
    simMemory->get_size(),
    simMemory->get_img_size(),
    flash_dev.img_size,
    crc32_z(0, reinterpret_cast<const uint8_t *>(flash_dev.base), flash_dev.size)};
  auto header = expected;
  transfer(header.data(), sizeof(header));
  if (header != expected)
    throw std::runtime_error("Incompatible GRHSIM snapshot build, reference, image, RAM or flash");
}

#ifndef CONFIG_NO_DIFFTEST
// All four RAM images are anonymous, private mmap regions. The default
// image spans nearly 8 TiB. Reading every byte would fault in empty pages.
template <bool loading> void sparse_memory(const Transfer &transfer, void *memory, uint64_t size) {
  auto base = static_cast<uint8_t *>(memory);
  if (!base || memory == MAP_FAILED || !size)
    throw std::runtime_error("Invalid GRHSIM snapshot RAM");
  if (loading) {
    // Discard startup image data, including pages that became zero before save.
    if (madvise(base, size, MADV_DONTNEED))
      throw std::runtime_error("Cannot reset GRHSIM snapshot RAM");
    uint64_t next = 0;
    for (;;) {
      uint64_t offset, bytes;
      transfer(&offset, sizeof(offset));
      if (offset == size)
        return;
      transfer(&bytes, sizeof(bytes));
      if (offset < next || offset >= size || !bytes || bytes > size - offset)
        throw std::runtime_error("Invalid GRHSIM snapshot RAM range");
      transfer(base + offset, bytes);
      next = offset + bytes;
    }
  }

  auto save = [&](uint64_t offset, uint64_t bytes) {
    transfer(&offset, sizeof(offset));
    transfer(&bytes, sizeof(bytes));
    transfer(base + offset, bytes);
  };
  if (size <= (UINT64_C(256) << 20)) {
    save(0, size);
  } else {
#ifdef PAGEMAP_SCAN
    std::unique_ptr<FILE, decltype(&fclose)> file(fopen("/proc/self/pagemap", "rb"), fclose);
    if (!file)
      throw std::runtime_error("Cannot open pagemap for GRHSIM snapshot");
    page_region regions[256];
    const auto begin = reinterpret_cast<uintptr_t>(base);
    pm_scan_arg scan{};
    scan.size = sizeof(scan);
    scan.start = begin;
    scan.end = begin + size;
    scan.vec = reinterpret_cast<uintptr_t>(regions);
    scan.vec_len = sizeof(regions) / sizeof(regions[0]);
    scan.return_mask = scan.category_anyof_mask = PAGE_IS_PRESENT | PAGE_IS_SWAPPED;
    while (scan.start < scan.end) {
      int found = ioctl(fileno(file.get()), PAGEMAP_SCAN, &scan);
      if (found < 0 || scan.walk_end <= scan.start)
        throw std::runtime_error("GRHSIM sparse snapshot requires Linux PAGEMAP_SCAN");
      for (int i = 0; i < found; ++i) {
        const auto &region = regions[i];
        save(region.start - begin, std::min(region.end, scan.end) - region.start);
      }
      scan.start = scan.walk_end;
    }
#else
    throw std::runtime_error("GRHSIM sparse snapshot requires Linux PAGEMAP_SCAN headers");
#endif
  }
  transfer(&size, sizeof(size));
}

// NEMU 75ef4aed, riscv64-xs-kmhv2-ref_defconfig. regcpy stops before the
// reservation and interrupt inputs. uarchstatus_sync can invalidate a
// reservation but cannot reinstate it. Only transfer value fields, leaving
// the trigger and priority table pointers owned by the new process.
void reference_aux_state(const Transfer &transfer, const NemuSymbols &nemu) {
  struct CpuLayout {
    ref_state_t registers;
    uint64_t difftest_state_end;
    bool amo;
    uint32_t pbmt;
    bool vector_access, vector_store, vector_unit_store;
    int mem_exception;
    uint32_t instr;
    uint64_t lr_addr, lr_valid;
    bool intr, guided_exec;
    ExecutionGuide guide;
    NonRegInterruptPending pending;
    uint64_t debug_pc;
    struct {
      uint64_t pc;
      bool mem_access, is_load;
      uint64_t vaddr;
    } query;
    void *trigger;
    bool nmi, hvictl, critical_error;
    uint64_t trap_info[3];
    InterruptDelegate delegate;
    FromAIA aia;
    void *priorities[5], *sorted[3];
    bool external_interrupt_select;
    uint64_t old_mtopei, old_stopei, old_vstopei, old_mtopi, old_stopi, old_vstopi, hideleg_reg;
  };
  // snapshot_identity has already verified the exact reference library.
  if (sizeof(CpuLayout) != 1784 || *nemu.symbol<const int *>("DIFFTEST_REG_SIZE") != sizeof(ref_state_t))
    throw std::runtime_error("Incompatible NEMU snapshot CPU layout");
  auto cpu = nemu.symbol<uint8_t *>("cpu");
  constexpr size_t lr = offsetof(CpuLayout, lr_addr);
  constexpr size_t nmi = offsetof(CpuLayout, nmi);
  constexpr size_t external = offsetof(CpuLayout, external_interrupt_select);
  transfer(cpu + lr, offsetof(CpuLayout, trigger) - lr);
  transfer(cpu + nmi, offsetof(CpuLayout, priorities) - nmi);
  transfer(cpu + external, sizeof(CpuLayout) - external);
}

template <bool loading> void reference_memory(const Transfer &transfer, RefProxy &proxy) {
  const NemuSymbols nemu(proxy);
  reference_aux_state(transfer, nemu);
  const auto size = *nemu.symbol<const uint64_t *>("MEMORY_SIZE");
  if (size != simMemory->get_size())
    throw std::runtime_error("NEMU and DUT RAM sizes differ");
  auto get_pmem = nemu.symbol<uint8_t *(*)()>("get_pmem");
  sparse_memory<loading>(transfer, get_pmem(), size);

  // A retired store can still await verification against an RTL event. Rotate
  // the queue once when saving to leave NEMU in the original order.
  struct Store {
    uint64_t address, data;
    uint8_t mask;
    uint64_t pc;
  };
  static_assert(sizeof(Store) == 32, "NEMU Store ABI mismatch");
  auto count = nemu.symbol<size_t (*)()>("store_queue_size");
  auto overflow = nemu.symbol<bool (*)()>("store_queue_overflow");
  auto front = nemu.symbol<Store (*)()>("store_queue_front");
  auto pop = nemu.symbol<void (*)()>("store_queue_pop");
  auto push = nemu.symbol<void (*)(Store)>("store_queue_push");
  size_t pending = count();
  if (overflow() || (loading && pending))
    throw std::runtime_error("Invalid NEMU store queue state");
  transfer(&pending, sizeof(pending));
  if (pending > 65535)
    throw std::runtime_error("Invalid NEMU store count");
  for (size_t i = 0; i < pending; ++i) {
    Store item{};
    if (!loading) {
      item = front();
      pop();
      push(item);
    }
    transfer(&item.address, sizeof(item.address));
    transfer(&item.data, sizeof(item.data));
    transfer(&item.mask, sizeof(item.mask));
    transfer(&item.pc, sizeof(item.pc));
    if (loading)
      push(item);
  }
  if (count() != pending || overflow())
    throw std::runtime_error("Cannot restore NEMU store queue");
}
#endif

struct Slot {
  std::string path;
  std::vector<uint8_t> bytes;

  void append(const uint8_t *block, size_t size) {
    const size_t pos = bytes.size();
    uLongf length = compressBound(size);
    bytes.resize(pos + sizeof(uint32_t) + length);
    if (compress2(bytes.data() + pos + sizeof(uint32_t), &length, block, size, Z_BEST_SPEED) != Z_OK)
      throw std::runtime_error("GRHSIM snapshot compression failed");
    const uint32_t encoded = length;
    memcpy(bytes.data() + pos, &encoded, sizeof(encoded));
    bytes.resize(pos + sizeof(encoded) + length);
  }

  void save(const struct stat &guest_file) {
    if (bytes.empty())
      return;
    struct stat output{};
    if (stat(path.c_str(), &output) == 0 &&
        (!S_ISREG(output.st_mode) || (output.st_dev == guest_file.st_dev && output.st_ino == guest_file.st_ino)))
      throw std::runtime_error("Unsafe GRHSIM snapshot destination " + path);
    std::string tmp = path + ".XXXXXX";
    int fd = mkstemp(&tmp[0]);
    if (fd < 0)
      throw std::runtime_error("Cannot create GRHSIM snapshot " + path);
    FILE *out = fdopen(fd, "wb");
    const uint32_t crc = crc32_z(0, bytes.data(), bytes.size());
    bool ok =
        out && fwrite(&crc, sizeof(crc), 1, out) == 1 && fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
    if (out)
      ok = fclose(out) == 0 && ok;
    else
      close(fd);
    if (!ok || rename(tmp.c_str(), path.c_str())) {
      unlink(tmp.c_str());
      throw std::runtime_error("Cannot save GRHSIM snapshot " + path);
    }
    Info("Saved GRHSIM snapshot to %s\n", path.c_str());
    bytes.clear();
  }
};

struct Reader {
  std::ifstream file;
  std::vector<uint8_t> encoded;
  std::array<uint8_t, block_size> block;
  size_t pos = 0;
  uLongf length = 0;

  explicit Reader(const char *path) : encoded(compressBound(block_size)) {
    regular_input(path);
    file.open(path, std::ios::binary);
    if (!file)
      throw std::runtime_error(std::string("Cannot open GRHSIM snapshot ") + path);
    // Check the entire stream before mutating the DUT, reference or devices.
    uint32_t expected, crc = 0;
    if (!file.read(reinterpret_cast<char *>(&expected), sizeof(expected)))
      throw std::runtime_error("Truncated GRHSIM snapshot header");
    while (file) {
      file.read(reinterpret_cast<char *>(block.data()), block.size());
      crc = crc32(crc, block.data(), file.gcount());
    }
    if (!file.eof() || file.bad() || crc != expected)
      throw std::runtime_error("GRHSIM snapshot checksum mismatch");
    file.clear();
    file.seekg(sizeof(expected));
  }

  void read(void *data, size_t size) {
    auto dst = static_cast<uint8_t *>(data);
    while (size) {
      if (pos == length) {
        uint32_t n;
        if (!file.read(reinterpret_cast<char *>(&n), sizeof(n)) || n > encoded.size() ||
            !file.read(reinterpret_cast<char *>(encoded.data()), n))
          throw std::runtime_error("Truncated or invalid GRHSIM snapshot");
        uLong consumed = n;
        length = block.size();
        if (uncompress2(block.data(), &length, encoded.data(), &consumed) != Z_OK || !length || consumed != n)
          throw std::runtime_error("Corrupt GRHSIM snapshot block");
        pos = 0;
      }
      size_t n = std::min(size, size_t(length - pos));
      memcpy(dst, block.data() + pos, n);
      pos += n;
      size -= n;
      dst += n;
    }
  }

  void finish() {
    if (pos != length || file.peek() != EOF || file.bad())
      throw std::runtime_error("Invalid GRHSIM snapshot end");
  }
};

#ifndef CONFIG_NO_DIFFTEST
// Only the pointer-free value state is copied as bytes. Pending events are
// reconstructed separately. Recent diagnostic history belongs to the new run.
template <bool loading> void diff_state(const Transfer &transfer, DiffState &state) {
  auto diff = difftest[0];
  static_assert(std::is_trivially_copyable<DiffStateValues>::value, "Snapshot requires plain DiffStateValues");
  static_assert(std::is_trivially_copyable<DiffTestState>::value, "Snapshot requires plain DiffTestState");
  transfer(diff->dut, sizeof(*diff->dut));
  transfer(static_cast<DiffStateValues *>(&state), sizeof(DiffStateValues));
  if (loading)
    state.dump_commit_trace = false;
#ifdef CONFIG_DIFFTEST_STOREEVENT
  auto &stores = state.store_event_queue;
  size_t count = stores.size();
  transfer(&count, sizeof(count));
  if (loading) {
    stores = {};
    while (count--) {
      DiffState::StoreCommit item;
      transfer(&item, sizeof(item));
      stores.push(item);
    }
  } else {
    auto pending = stores;
    while (!pending.empty()) {
      transfer(&pending.front(), sizeof(pending.front()));
      pending.pop();
    }
  }
#endif
#ifdef CONFIG_DIFFTEST_CMOINVALEVENT
  auto &invalidations = state.cmo_inval_event_set;
  size_t entries = invalidations.size();
  transfer(&entries, sizeof(entries));
  if (loading) {
    invalidations.clear();
    while (entries--) {
      uint64_t addr;
      transfer(&addr, sizeof(addr));
      invalidations.insert(addr);
    }
  } else {
    for (auto addr: invalidations)
      transfer(&addr, sizeof(addr));
  }
#endif
  sparse_memory<loading>(transfer, simMemory->as_ptr(), simMemory->get_size());
  if (diff->proxy) {
    reference_memory<loading>(transfer, *diff->proxy);
    sparse_memory<loading>(transfer, pmem, simMemory->get_size());
    sparse_memory<loading>(transfer, pmem_flag, simMemory->get_size());
  }
}
#endif
} // namespace

struct GrhsimSim::Snapshots {
  FileIdentity guest_image{};
  struct stat guest_file{};
  uint64_t cycle = 0;
  uint32_t last_ms = 0;
  bool taken = false;
#ifdef WITH_DRAMSIM3
  GrhsimDramSnapshot dram;
#endif
  Slot slots[2];
  unsigned next = 0;
  std::array<uint8_t, block_size> block;
  size_t used = 0;

  void write(void *data, size_t size) {
    auto src = static_cast<const uint8_t *>(data);
    while (size) {
      size_t n = std::min(size, block.size() - used);
      memcpy(block.data() + used, src, n);
      used += n;
      src += n;
      size -= n;
      if (used == block.size())
        flush();
    }
  }

  void flush() {
    if (used)
      slots[next].append(block.data(), used);
    used = 0;
  }
};

GrhsimSim::GrhsimSim() {
  dut.init();
}

GrhsimSim::~GrhsimSim() = default;

void GrhsimSim::init_snapshots(Emulator &emu) try {
#if defined(CONFIG_NO_DIFFTEST) || defined(WITH_MCSIM) || defined(CONFIG_DIFFTEST_AMUCTRLEVENT) || \
    defined(CONFIG_DIFFTEST_STOREHASHEVENT) || defined(CONFIG_DIFFTEST_MSYNCEVENT) ||              \
    defined(CONFIG_DIFFTEST_SQUASH) || defined(CONFIG_DIFFTEST_FAST_REF) || defined(CONFIG_DIFFTEST_REPLAY)
  throw std::runtime_error("Unsupported GRHSIM snapshot configuration (Difftest, events or memory backend)");
#else
  if (NUM_CORES != 1 || CONFIG_DIFFTEST_ZONESIZE != 1 || CONFIG_DIFFTEST_BUFLEN != 1)
    throw std::runtime_error("GRHSIM snapshots require single-core, single-buffer Difftest");
  if (!simMemory->as_ptr())
    throw std::runtime_error("GRHSIM snapshots require linear RAM");

  const auto &args = emu.args;
  snapshots = std::make_unique<Snapshots>();
  if (args.image && *args.image && strcmp(args.image, "/dev/zero"))
    snapshots->guest_image = identity(args.image, &snapshots->guest_file);
#ifdef WITH_DRAMSIM3
  snapshots->dram.init(args.dramsim3_ini, args.enable_snapshot);
#endif
  if (args.snapshot_path) {
    Info("loading from snapshot `%s`...\n", args.snapshot_path);
    auto reader = std::make_unique<Reader>(args.snapshot_path);
    transfer_snapshot<true>(emu, [&](void *data, size_t size) { reader->read(data, size); });
    reader->finish();
    const uint64_t cycle = difftest[0]->get_trap_event()->cycleCnt;
    Info("model cycleCnt = %" PRIu64 "\n", cycle);
    set_log_begin(args.log_begin);
    set_log_end(args.log_end);
    if (args.enable_waveform) {
      const uint64_t first = std::max(args.log_begin, cycle);
      waveform_init(args.enable_waveform_full ? 2 * first : first, args.wave_path);
    }
  }
  if (args.enable_snapshot) {
    if (const char *at = std::getenv("GRHSIM_SNAPSHOT_CYCLE")) {
      char *end;
      errno = 0;
      snapshots->cycle = std::strtoull(at, &end, 10);
      if (errno || *at < '0' || *at > '9' || *end || snapshots->cycle <= emu.cycles)
        throw std::runtime_error("GRHSIM_SNAPSHOT_CYCLE must be a future guest cycle");
    }
  }
#endif
} catch (const std::exception &error) {
  debug_error(error);
}

#ifndef CONFIG_NO_DIFFTEST
template <bool loading> void GrhsimSim::transfer_snapshot(Emulator &emu, const Transfer &transfer) {
  char header[sizeof(magic)];
  memcpy(header, magic, sizeof(header));
  transfer(header, sizeof(header));
  if (memcmp(header, magic, sizeof(header)))
    throw std::runtime_error("Wrong GRHSIM snapshot format");
  snapshot_identity(transfer, snapshots->guest_image);
  uint8_t initialized = settled;
  transfer(&initialized, sizeof(initialized));
  if (initialized > 1)
    throw std::runtime_error("Invalid GRHSIM snapshot clock state");
  if constexpr (loading) {
    dut.load_snapshot(transfer);
#if WOLVRIX_GRHSIM_DEBUG_HISTORY
    observer().transfer_history(transfer, true);
#elif WOLVRIX_GRHSIM_COVERAGE
    if (debug) debug->resync();
#endif
    settled = initialized;
  } else {
    dut.save_snapshot(transfer);
#if WOLVRIX_GRHSIM_DEBUG_HISTORY
    observer().transfer_history(transfer, false);
#endif
  }

  transfer(&emu.cycles, sizeof(emu.cycles));
  transfer(&emu.args.warmup_instr, sizeof(emu.args.warmup_instr));
  transfer(&emu.stuck_timer, sizeof(emu.stuck_timer));
  transfer(emu.last_stuck_check_cycle, sizeof(emu.last_stuck_check_cycle));
  transfer(emu.last_stuck_check_instr, sizeof(emu.last_stuck_check_instr));

  auto diff = difftest[0];
  if (auto proxy = diff->proxy) {
    uint64_t csr[4096] = {};
    if constexpr (!loading) {
      proxy->sync();
      proxy->ref_csrcpy(csr, REF_TO_DUT);
    }
    transfer(&proxy->state, sizeof(proxy->state));
    transfer(csr, sizeof(csr));
    if constexpr (loading) {
      proxy->ref_regcpy(&proxy->state, DUT_TO_REF, false);
      proxy->ref_csrcpy(csr, DUT_TO_REF);
    }
  }
  long offset = -1;
  if (!loading && fp && (offset = ftell(fp)) < 0)
    throw std::runtime_error("Cannot read GRHSIM snapshot SD card position");
  transfer(&offset, sizeof(offset));
  if (loading && (fp ? offset < 0 || fseek(fp, offset, SEEK_SET) != 0 : offset != -1))
    throw std::runtime_error("Cannot restore GRHSIM snapshot SD card position");

  diff_state<loading>(transfer, *diff->state);
#ifdef WITH_DRAMSIM3
  if constexpr (loading)
    snapshots->dram.load(transfer);
  else
    snapshots->dram.save(transfer);
#endif
  if (loading && diff->proxy && diff->state->has_commit)
    diff->proxy->flash_init(reinterpret_cast<const uint8_t *>(flash_dev.base), flash_dev.img_size, flash_dev.img_path);
}
#endif

void GrhsimSim::snapshot_tick(Emulator &emu) try {
#ifndef CONFIG_NO_DIFFTEST
  auto &history = *snapshots;
  if (history.cycle) {
    if (emu.cycles != history.cycle)
      return;
  } else if (history.taken) {
    if (uptime() - history.last_ms < 1000 * SNAPSHOT_INTERVAL)
      return;
  } else {
    // NEMU is initialized on the first commit.
    auto diff = difftest[0];
    if (emu.args.enable_diff ? !diff->state->has_commit : !diff->get_trap_event()->instrCnt)
      return;
  }
  Info("Capturing GRHSIM snapshot at guest cycle %" PRIu64 "\n", emu.cycles);
  auto &slot = history.slots[history.next];
  slot.bytes.clear();
  const char *path = std::getenv("GRHSIM_SNAPSHOT_PATH");
  slot.path = path && *path ? path : debug_path(".snapshot");
  transfer_snapshot<false>(emu, [&](void *data, size_t size) { history.write(data, size); });
  history.flush();
  history.next ^= 1;
  history.taken = true;
  history.last_ms = uptime();
  if (history.cycle) {
    snapshot_save(-1);
#ifdef WITH_DRAMSIM3
    history.dram.stop();
#endif
  }
#endif
} catch (const std::exception &error) {
  debug_error(error);
}

void GrhsimSim::snapshot_save(int index) try {
  if (index < -1 || index > 1)
    throw std::runtime_error("Invalid GRHSIM snapshot slot");
  if (index >= 0) {
    snapshots->slots[index].save(snapshots->guest_file);
    return;
  }
  // Save oldest first so a fixed path retains the newest checkpoint.
  snapshots->slots[snapshots->next].save(snapshots->guest_file);
  snapshots->slots[snapshots->next ^ 1].save(snapshots->guest_file);
} catch (const std::exception &error) {
  debug_error(error);
}

bool GrhsimSim::finish_snapshots(uint64_t cycles) {
  if (!snapshots->taken) {
    if (snapshots->cycle)
      fprintf(stderr, "Simulation ended at guest cycle %" PRIu64
                      " without capturing GRHSIM snapshot at guest cycle %" PRIu64 "\n",
              cycles, snapshots->cycle);
    else
      fprintf(stderr, "Simulation ended before the first commit, no GRHSIM snapshot taken\n");
    return false;
  }
  snapshot_save(-1);
  return true;
}
#endif // WOLVRIX_GRHSIM_SNAPSHOT
