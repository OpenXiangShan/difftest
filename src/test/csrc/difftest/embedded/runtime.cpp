#include "difftest.h"
#include "goldenmem.h"
#include "rtl_difftest.h"
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/mman.h>

// No emulator frontend, hardware memory, signal handling, or external disassembler.
bool sim_verbose = false;
int eprintf(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  int result = vfprintf(stderr, fmt, args);
  va_end(args);
  return result;
}
bool spike_valid() {
  return false;
}
const char *spike_dasm(uint64_t) {
  return "";
}

static_assert(sizeof(ref_state_t) == 1376 && sizeof(rtl_difftest_state) == sizeof(ref_state_t),
              "RV64GCVH NEMU layout changed");
static_assert(sizeof(DifftestArchVecRegState) == sizeof(rtl_difftest_state::vr), "expected VLEN=128");
static_assert(sizeof(DifftestCSRState) == sizeof(rtl_difftest_csr), "CSR profile changed");
static_assert(sizeof(DifftestHCSRState) == sizeof(rtl_difftest_hcsr), "HCSR profile changed");
static_assert(sizeof(DifftestVecCSRState) == 7 * sizeof(uint64_t), "VCSR profile changed");
#define CHECK_OFFSET(field, native) static_assert(offsetof(rtl_difftest_state, field) == offsetof(ref_state_t, native))
CHECK_OFFSET(csr, csr);
CHECK_OFFSET(pc, pc);
CHECK_OFFSET(hcsr, hcsr);
CHECK_OFFSET(vr, vrf);
CHECK_OFFSET(vstart, vcsr);
CHECK_OFFSET(fcsr, fcsr);
#undef CHECK_OFFSET
static_assert(CONFIG_DIFF_COMMIT_WIDTH == 1 && NUM_CORES == 1, "embedded profile must be single lane/core");
static_assert(CONFIG_DIFF_SBUFFER_WIDTH == 1 && sizeof(DifftestSbufferEvent::data) == 64, "expected one 64-byte line");
static_assert(CONFIG_DIFF_STORE_WIDTH == 2, "a scalar store can span two physical words");

void AbstractRefProxy::validate_embedded_ref() {
  // A rejected library must return a C ABI error before ref_init, not abort the host.
  std::unique_ptr<void, int (*)(void *)> guard(handler, dlclose);
  auto size = static_cast<const uint32_t *>(dlsym(handler, "DIFFTEST_REG_SIZE"));
  auto profile = static_cast<const uint32_t *>(dlsym(handler, "RTL_DIFFTEST_REF_PROFILE"));
  // clang-format off
  if (!size || *size != sizeof(ref_state_t))
    throw std::invalid_argument("reference DIFFTEST_REG_SIZE does not match RV64GCVH");
  if (!profile || *profile != RTL_DIFFTEST_REF_PROFILE)
    throw std::invalid_argument("reference RTL_DIFFTEST_REF_PROFILE does not match RV64GCVH");
#define RequireRefFunc(member, name, ...) \
  if (!member) throw std::invalid_argument("reference missing required symbol " #name);
  REF_ALL(RequireRefFunc)
  RequireRefFunc(ref_set_ramsize, difftest_set_ramsize)
  RequireRefFunc(ref_guided_exec, difftest_guided_exec)
  RequireRefFunc(ref_non_reg_interrupt_pending, difftest_non_reg_interrupt_pending)
  RequireRefFunc(ref_close, difftest_close)
  RequireRefFunc(ref_status, difftest_status)
#undef RequireRefFunc
  guard.release();
  // clang-format on
}

struct rtl_difftest_handle {
  std::string reference;
  std::unique_ptr<Difftest> checker;
  DiffTestState dut{};
  rtl_difftest_stats stats{};
  uint64_t ram_base = 0, ram_size = 0, loaded_end = 0;
  uint64_t sequence = 0, next_pc = 0;
  bool initialized = false, finished = false, failed = false, has_sequence = false;
  std::string error;
  std::deque<rtl_difftest_event> recent;

  ~rtl_difftest_handle() {
    difftest_ref_so = nullptr;
  }
};

namespace {
rtl_difftest_handle *active = nullptr;
const char *const csr_names[] = {"privilege_mode", "mstatus",  "sstatus", "mepc",   "sepc", "mtval", "stval",
                                 "mtvec",          "stvec",    "mcause",  "scause", "satp", "mip",   "mie",
                                 "mscratch",       "sscratch", "mideleg", "medeleg"};

void copy_state(const rtl_difftest_state &src, DiffTestRegState &dst) {
  std::copy_n(src.gpr, 32, dst.xrf.value);
  std::copy_n(src.fpr, 32, dst.frf.value);
  memcpy(&dst.csr, &src.csr, sizeof(dst.csr));
  memcpy(&dst.hcsr, &src.hcsr, sizeof(dst.hcsr));
  memcpy(dst.vrf.value, src.vr, sizeof(src.vr));
  memcpy(&dst.vcsr, &src.vstart, sizeof(dst.vcsr));
  dst.fcsr.fcsr = src.fcsr;
}

void set_external_interrupts(DiffTestState &dut, uint64_t mip) {
  // Only machine pending bits are unambiguous hardware inputs. Preserve
  // SSIP, STIP and SEIP as checked CSR state because software can set them.
  auto &pending = dut.non_reg_interrupt_pending;
  pending.valid = 1;
  pending.platformIRPMsip = (mip >> 3) & 1;
  pending.platformIRPMtip = (mip >> 7) & 1;
  pending.platformIRPMeip = (mip >> 11) & 1;
}

int error(rtl_difftest_handle *h, int status, const std::string &message, bool terminal = false) {
  if (!h->failed) {
    h->error = message;
    h->failed = terminal;
  }
  return status;
}

std::string context(rtl_difftest_handle *h, const std::string &message) {
  std::ostringstream out;
  out << "rtl DiffTest core=0 reference=" << h->reference << " " << message;
  if (!h->recent.empty()) {
    const auto &event = h->recent.back();
    out << " cycle=" << std::dec << event.cycle << " pc=0x" << std::hex << event.pc << " next_pc=0x" << h->next_pc;
    if (event.n_fused)
      out << " n_fused=1 fused_instruction=0x" << event.fused_instruction;
    out << "\nrecent transitions (sequence pc instruction):";
    for (const auto &e: h->recent)
      out << "\n  " << std::dec << e.sequence << " 0x" << std::hex << e.pc << " 0x" << e.instruction;
  }
  return out.str();
}

int mismatch(rtl_difftest_handle *h, const std::string &field, uint64_t dut, uint64_t ref) {
  std::ostringstream out;
  out << "sequence=" << std::dec << h->recent.back().sequence << " " << field << " DUT=0x" << std::hex << dut
      << " REF=0x" << ref;
  return error(h, RTL_DIFFTEST_MISMATCH, context(h, out.str()), true);
}

int describe_store_mismatch(rtl_difftest_handle *h, const StoreChecker::Mismatch &store) {
  if (store.dut.addr != store.ref_addr)
    return mismatch(h, "Store.addr", store.dut.addr, store.ref_addr);
  if (store.dut.mask != store.ref_mask)
    return mismatch(h, "Store.mask", store.dut.mask, store.ref_mask);
  if (store.dut.data != store.ref_data)
    return mismatch(h, "Store.data", store.dut.data, store.ref_data);
  // NEMU leaves the input values unchanged when the REF queue is empty.
  return mismatch(h, "Store.present", 1, 0);
}

// This is diagnostic formatting after the shared checker has returned a failure.
// RefProxy::compare owns the architectural comparison.
int describe_mismatch(rtl_difftest_handle *h) {
  const auto &dut = h->dut.regs;
  const auto &ref = h->checker->proxy->state;
  for (unsigned i = 0; i < 32; ++i) {
    if (dut.xrf.value[i] != ref.xrf.value[i])
      return mismatch(h, "gpr[" + std::to_string(i) + "]", dut.xrf.value[i], ref.xrf.value[i]);
  }
  for (unsigned i = 0; i < 32; ++i) {
    if (dut.frf.value[i] != ref.frf.value[i])
      return mismatch(h, "fpr[" + std::to_string(i) + "]", dut.frf.value[i], ref.frf.value[i]);
  }
  uint64_t dut_csr[18], ref_csr[18];
  memcpy(dut_csr, &dut.csr, sizeof(dut_csr));
  memcpy(ref_csr, &ref.csr, sizeof(ref_csr));
  for (unsigned i = 0; i < 18; ++i) {
    if (dut_csr[i] != ref_csr[i])
      return mismatch(h, csr_names[i], dut_csr[i], ref_csr[i]);
  }
  for (unsigned i = 0; i < 64; ++i) {
    if (dut.vrf.value[i] != ref.vrf.value[i])
      return mismatch(h, "vr[" + std::to_string(i / 2) + "][" + std::to_string(i % 2) + "]", dut.vrf.value[i],
                      ref.vrf.value[i]);
  }
#define CHECK_VCSR(field)               \
  if (dut.vcsr.field != ref.vcsr.field) \
  return mismatch(h, #field, dut.vcsr.field, ref.vcsr.field)
  CHECK_VCSR(vstart);
  CHECK_VCSR(vxsat);
  CHECK_VCSR(vxrm);
  CHECK_VCSR(vcsr);
  CHECK_VCSR(vl);
  CHECK_VCSR(vtype);
  CHECK_VCSR(vlenb);
#undef CHECK_VCSR
  if (dut.fcsr.fcsr != ref.fcsr.fcsr)
    return mismatch(h, "fcsr", dut.fcsr.fcsr, ref.fcsr.fcsr);
  h->checker->proxy->display(&h->dut);
  return error(h, RTL_DIFFTEST_MISMATCH, context(h, "shared checker reported a mismatch"), true);
}

bool scalar_mmio(uint32_t instruction, bool &writes, unsigned &destination) {
  if ((instruction & 3) == 3) {
    const unsigned opcode = instruction & 0x7f, funct3 = (instruction >> 12) & 7;
    writes = opcode == 3;
    destination = writes ? ((instruction >> 7) & 31) : 0;
    return (opcode == 3 && funct3 <= 6) || (opcode == 0x23 && funct3 <= 3);
  }
  const unsigned quadrant = instruction & 3, funct3 = (instruction >> 13) & 7;
  writes = funct3 == 2 || funct3 == 3;
  destination = !writes ? 0 : quadrant == 0 ? 8 + ((instruction >> 2) & 7) : (instruction >> 7) & 31;
  if (quadrant == 2 && writes && destination == 0)
    return false; // C.LWSP and C.LDSP reserve rd=x0.
  return (quadrant == 0 || quadrant == 2) && (writes || funct3 == 6 || funct3 == 7);
}

// The host chooses fusion patterns. Only the MMIO skip needs to establish
// that the prefix computes an address and cannot itself access a device.
bool mmio_address(uint32_t instruction) {
  return (instruction & 0xfe00707f) == 0x33 ||                       // ADD
         (instruction & 0x707f) == 0x13 ||                           // ADDI
         (instruction & 0x7f) == 0x17 ||                             // AUIPC
         (instruction & 0xe003) == 0x1 ||                            // C.ADDI
         ((instruction & 0xf003) == 0x9002 && (instruction & 0x7c)); // C.ADD, excluding C.JALR and C.EBREAK
}

constexpr unsigned skip_mask = RTL_DIFFTEST_SKIP_MMIO | RTL_DIFFTEST_SKIP_COUNTER;

int validate_trap(rtl_difftest_handle *h, const rtl_difftest_event &event, const rtl_difftest_state &post) {
  const auto &csr = post.csr;
  const bool interrupt = event.kind == RTL_DIFFTEST_INTERRUPT;
  const uint64_t cause = event.cause;
  if (interrupt) {
    if (cause != 1 && cause != 3 && cause != 5 && cause != 7 && cause != 9 && cause != 11)
      return error(h, RTL_DIFFTEST_UNSUPPORTED, "interrupt outside RV64GCVH profile");
  } else if (cause == 14 || (cause > 15 && cause < 20) || cause > 23) {
    return error(h, RTL_DIFFTEST_UNSUPPORTED, "exception outside RV64GCVH profile");
  }
  if (event.flags || event.write_kind != RTL_DIFFTEST_WRITE_NONE || event.destination)
    return error(h, RTL_DIFFTEST_INVALID, "trap events cannot carry commit metadata");

  // ArchEventChecker executes most exceptions directly on the REF. Check
  // that the caller's event describes the reported trap before advancing it.
  const bool machine = csr.privilege_mode == 3;
  if (!machine && csr.privilege_mode != 1)
    return error(h, RTL_DIFFTEST_INVALID, "expected a machine or supervisor trap");
  const bool vs = post.hcsr.virt_mode;
  const auto trap_cause = machine ? csr.mcause : vs ? post.hcsr.vscause : csr.scause;
  const auto epc = machine ? csr.mepc : vs ? post.hcsr.vsepc : csr.sepc;
  if (trap_cause != (cause | (uint64_t(interrupt) << 63)))
    return error(h, RTL_DIFFTEST_INVALID, "trap cause disagrees with post-state cause CSR");
  if (epc != event.pc)
    return error(h, RTL_DIFFTEST_INVALID, "trap PC disagrees with post-state EPC");
  return RTL_DIFFTEST_OK;
}

// Return zero for scalar instructions, including FP loads and stores.
unsigned vector_opcode(uint32_t inst) {
  const unsigned opcode = inst & 0x7f;
  if (opcode == 0x57)
    return opcode;
  const unsigned width = (inst >> 12) & 7;
  return (opcode == 0x07 || opcode == 0x27) && (width == 0 || width >= 5) ? opcode : 0;
}

bool valid_store_range(const rtl_difftest_handle &h, uint64_t addr, unsigned bytes, uint64_t mask) {
  const auto end = h.ram_base + h.ram_size;
  if (addr % bytes || addr < h.ram_base || addr >= end)
    return false;
  const auto remaining = end - addr;
  return remaining >= bytes || !(mask >> remaining);
}

bool counter_permitted(RefProxy &proxy, uint32_t instruction) {
  // Check the pre-commit privilege, never the supplied post-state.
  const auto mode = proxy.state.csr.privilegeMode;
  if (mode == 3)
    return true;
  const unsigned csr = instruction >> 20;
  if (csr < 0xc00)
    return false; // Machine counters.

  // mcounteren and scounteren are not in the state ABI. Read the existing
  // NEMU CSR array only for a lower-privilege access to a read-only alias.
  constexpr unsigned mcounteren = 0x306, scounteren = 0x106;
  uint64_t csrs[4096];
  proxy.ref_csrcpy(csrs, REF_TO_DUT);
  const uint64_t bit = uint64_t{1} << (csr & 31);
  return (csrs[mcounteren] & bit) && (mode != 0 || (csrs[scounteren] & bit)) &&
         (!proxy.state.hcsr.virtMode || (proxy.state.hcsr.hcounteren & bit));
}

int validate_event(rtl_difftest_handle *h, const rtl_difftest_event &event, const rtl_difftest_state &post,
                   unsigned vec_op) {
  if (event.kind > RTL_DIFFTEST_INTERRUPT || event.write_kind > RTL_DIFFTEST_WRITE_FP || event.destination >= 32 ||
      event.flags & ~(skip_mask | RTL_DIFFTEST_SC_VALID | RTL_DIFFTEST_SC_SUCCESS))
    return error(h, RTL_DIFFTEST_UNSUPPORTED, "unsupported event kind, flags, or register destination");
  if (h->has_sequence && event.sequence <= h->sequence)
    return error(h, RTL_DIFFTEST_INVALID, "event sequence must increase strictly");
  if (event.n_fused > 1 || bool(event.n_fused) != bool(event.fused_instruction) ||
      (event.n_fused && (event.kind != RTL_DIFFTEST_COMMIT || !event.instruction)))
    return error(h, RTL_DIFFTEST_INVALID, "fusion requires a commit with exactly one additional instruction");
  if (event.n_fused && (vec_op || vector_opcode(event.fused_instruction)))
    return error(h, RTL_DIFFTEST_UNSUPPORTED, "vector instructions cannot be fused");

  const auto &line = event.stores[0];
  const bool vec_store = vec_op == 0x27;
  const bool scalar_write = event.write_kind != RTL_DIFFTEST_WRITE_NONE || event.destination;
  if (event.vec_writes && (!vec_op || vec_store || event.kind != RTL_DIFFTEST_COMMIT))
    return error(h, RTL_DIFFTEST_INVALID, "invalid vector register write metadata");
  if (scalar_write && (event.vec_writes || vec_store || line.mask))
    return error(h, RTL_DIFFTEST_INVALID, "stores and vector register writes cannot carry scalar write metadata");

  const bool zero = event.kind == RTL_DIFFTEST_COMMIT && (event.instruction & 0xfff07fff) == 0x0040200f;
  if (line.w_line != zero || event.stores[1].w_line ||
      (zero && (line.mask != 0xff || line.data || event.stores[1].mask)))
    return error(h, RTL_DIFFTEST_INVALID, "cbo.zero requires one aligned whole-line zero store");
  if (event.stores[1].mask && !line.mask)
    return error(h, RTL_DIFFTEST_INVALID, "store fragments must start at slot zero");
  if (line.mask) {
    if (vec_op || event.kind != RTL_DIFFTEST_COMMIT || event.flags || event.n_fused ||
        (event.instruction & 0x7f) == 0x2f)
      return error(h, RTL_DIFFTEST_INVALID, "store fragments require an ordinary scalar RAM store");
    for (const auto &store: event.stores) {
      if (store.mask && !valid_store_range(*h, store.addr, zero ? 64 : 8, zero ? UINT64_MAX : store.mask))
        return error(h, RTL_DIFFTEST_INVALID, "invalid scalar store address or mask");
    }
  }
  if (event.vec_store_count) {
    // At most eight vector registers, with at least one active byte per beat.
    constexpr auto max_beats = 8 * sizeof(rtl_difftest_state::vr[0]);
    if (!vec_store || event.kind == RTL_DIFFTEST_INTERRUPT || !event.vec_stores || event.vec_store_count > max_beats)
      return error(h, RTL_DIFFTEST_INVALID, "invalid vector store array");
    // Validate the entire array before recording any part of a retryable event.
    for (uint32_t i = 0; i < event.vec_store_count; ++i) {
      const auto &beat = event.vec_stores[i];
      if (!beat.mask || beat.offset >= 16 || (beat.eew != 1 && beat.eew != 2 && beat.eew != 4 && beat.eew != 8) ||
          !valid_store_range(*h, beat.addr, 16, beat.mask))
        return error(h, RTL_DIFFTEST_INVALID, "invalid vector store beat");
    }
  }
  if (event.kind != RTL_DIFFTEST_COMMIT)
    return validate_trap(h, event, post);

  const unsigned skip = event.flags & skip_mask;
  const uint32_t last = event.n_fused ? event.fused_instruction : event.instruction;
  const bool counter = rtl_difftest_counter_access(last);
  if (event.n_fused && (rtl_difftest_counter_access(event.instruction) || counter))
    return error(h, RTL_DIFFTEST_UNSUPPORTED, "fused counter accesses are unsupported");
  if (event.n_fused && ((event.flags & ~RTL_DIFFTEST_SKIP_MMIO) || event.write_kind == RTL_DIFFTEST_WRITE_FP ||
                        (event.instruction & 0x7f) == 0x2f || (last & 0x7f) == 0x2f))
    return error(h, RTL_DIFFTEST_UNSUPPORTED, "fusion does not support atomics, counter skips or FP writes");
  if (skip == skip_mask || (event.flags & RTL_DIFFTEST_SC_SUCCESS && !(event.flags & RTL_DIFFTEST_SC_VALID)))
    return error(h, RTL_DIFFTEST_INVALID, "invalid transition flag combination");
  const bool is_sc = (event.instruction & 0xf800007f) == 0x1800002f;
  if (is_sc != bool(event.flags & RTL_DIFFTEST_SC_VALID))
    return error(h, RTL_DIFFTEST_INVALID, "SC instructions require explicit success/failure metadata");
  if (counter && skip != RTL_DIFFTEST_SKIP_COUNTER)
    return error(h, RTL_DIFFTEST_UNSUPPORTED, "counter commits require a counter skip");
  if (!skip)
    return RTL_DIFFTEST_OK;

  bool writes = true;
  unsigned destination = (last >> 7) & 31;
  if (event.write_kind == RTL_DIFFTEST_WRITE_FP ||
      (skip == RTL_DIFFTEST_SKIP_MMIO && !scalar_mmio(last, writes, destination)) ||
      (skip == RTL_DIFFTEST_SKIP_COUNTER && !rtl_difftest_counter_skippable(last)))
    return error(h, RTL_DIFFTEST_UNSUPPORTED, "skip requires a scalar integer device access or legal counter access");
  if (counter) {
    if (!counter_permitted(*h->checker->proxy, last))
      return error(h, RTL_DIFFTEST_UNSUPPORTED, "counter access denied in the current privilege mode");
    writes = destination != 0;
  }
  if (event.n_fused && (!writes || !mmio_address(event.instruction)))
    return error(h, RTL_DIFFTEST_UNSUPPORTED, "fused skip requires an address calculation followed by an MMIO load");
  if (event.destination != destination || (destination && event.write_kind != RTL_DIFFTEST_WRITE_INT) ||
      (!writes && event.write_kind != RTL_DIFFTEST_WRITE_NONE))
    return error(h, RTL_DIFFTEST_INVALID, "skip destination does not match the instruction's integer destination");
  return RTL_DIFFTEST_OK;
}
} // namespace

extern "C" uint32_t rtl_difftest_get_abi_version() {
  return RTL_DIFFTEST_ABI_VERSION;
}

extern "C" const char *rtl_difftest_build_info() {
  return "RTL DiffTest embedded ABI=5 profile=RV64GCVH-single-core-single-slot state=1376; shared "
         "Difftest/RefProxy/checkers";
}

extern "C" int rtl_difftest_create(const rtl_difftest_config *cfg, rtl_difftest_handle **output, char *message,
                                   size_t capacity) {
  if (output)
    *output = nullptr;
  auto fail = [&](int status, const std::string &text) {
    if (message && capacity)
      snprintf(message, capacity, "%s", text.c_str());
    return status;
  };
  try {
    if (!cfg || !output || cfg->struct_size != sizeof(*cfg))
      return fail(RTL_DIFFTEST_INVALID, "invalid configuration structure size or output pointer");
    if (cfg->abi_version != RTL_DIFFTEST_ABI_VERSION)
      return fail(RTL_DIFFTEST_INVALID, "unsupported embedded ABI version");
    if (active)
      return fail(RTL_DIFFTEST_UNSUPPORTED, "only one embedded DiffTest instance is supported");
    if (!cfg->reference_so || !*cfg->reference_so)
      return fail(RTL_DIFFTEST_INVALID, "reference library path is required");
    if (cfg->ram_base != 0x80000000ULL || !cfg->ram_size || cfg->ram_size > UINT64_MAX - cfg->ram_base)
      return fail(RTL_DIFFTEST_UNSUPPORTED, "reference requires nonempty RAM based at 0x80000000");
    auto h = std::make_unique<rtl_difftest_handle>();
    h->reference = cfg->reference_so;
    h->ram_base = cfg->ram_base;
    h->ram_size = cfg->ram_size;
    difftest_ref_so = h->reference.c_str();
    h->checker = std::make_unique<Difftest>(0);
    h->checker->dut = &h->dut;
    h->checker->update_nemuproxy(0, cfg->ram_size);
    const auto memory = h->checker->proxy->get_pmem();
    if (!memory || memory == MAP_FAILED)
      return fail(RTL_DIFFTEST_ERROR, "reference RAM allocation failed");
    h->checker->init_checkers();
    if (!init_goldenmem(h->ram_size))
      return fail(RTL_DIFFTEST_ERROR, "Golden Memory allocation failed");
    active = h.release();
    *output = active;
    if (message && capacity)
      *message = '\0';
    return RTL_DIFFTEST_OK;
  } catch (const std::invalid_argument &e) {
    return fail(RTL_DIFFTEST_INVALID, e.what());
  } catch (const std::exception &e) {
    return fail(RTL_DIFFTEST_ERROR, std::string("reference initialization failed: ") + e.what());
  } catch (...) {
    return fail(RTL_DIFFTEST_ERROR, "unknown reference initialization failure");
  }
}

extern "C" int rtl_difftest_load_memory(rtl_difftest_handle *h, uint64_t address, const void *data, size_t size) {
  if (!h || h != active)
    return RTL_DIFFTEST_INVALID;
  if (h->initialized || h->finished || h->failed)
    return error(h, RTL_DIFFTEST_INVALID, "RAM may only be loaded before initialization");
  if ((!data && size) || address < h->ram_base || size > h->ram_size || address - h->ram_base > h->ram_size - size)
    return error(h, RTL_DIFFTEST_INVALID, "RAM load is outside configured memory");
  try {
    if (size) {
      // NEMU's sparse initialization skips zero words. Use it only for
      // untouched RAM so a later chunk can overwrite earlier bytes with zero.
      auto proxy = h->checker->proxy;
      if (address >= h->loaded_end)
        proxy->mem_init(address, const_cast<void *>(data), size, DUT_TO_REF);
      else
        proxy->ref_memcpy(address, const_cast<void *>(data), size, DUT_TO_REF);
      // Keep untouched zero pages sparse for large checkpoint images.
      static const uint8_t zeros[4096] = {};
      const auto *src = static_cast<const uint8_t *>(data);
      auto *dst = pmem + (address - h->ram_base);
      for (size_t offset = 0; offset < size;) {
        const auto bytes = std::min(sizeof(zeros), size - offset);
        if (address + offset < h->loaded_end || memcmp(src + offset, zeros, bytes))
          memcpy(dst + offset, src + offset, bytes);
        offset += bytes;
      }
      h->loaded_end = std::max(h->loaded_end, address + size);
    }
    return RTL_DIFFTEST_OK;
  } catch (const std::exception &e) {
    return error(h, RTL_DIFFTEST_ERROR, e.what(), true);
  } catch (...) {
    return error(h, RTL_DIFFTEST_ERROR, "RAM import failed", true);
  }
}

extern "C" int rtl_difftest_initialize(rtl_difftest_handle *h, const rtl_difftest_state *initial) {
  if (!h || h != active)
    return RTL_DIFFTEST_INVALID;
  if (!initial || h->initialized || h->finished || h->failed)
    return error(h, RTL_DIFFTEST_INVALID, "initialization requires one execution-before state");
  if (initial->gpr[0] || initial->csr.privilege_mode > 3 || initial->csr.privilege_mode == 2)
    return error(h, RTL_DIFFTEST_INVALID, "invalid x0 or privilege mode");
  if (initial->vlenb != sizeof(initial->vr[0]))
    return error(h, RTL_DIFFTEST_INVALID, "RV64GCVH profile requires vlenb=16");
  try {
    copy_state(*initial, h->dut.regs);
    h->checker->proxy->regcpy(&h->dut.regs, initial->pc);
    set_external_interrupts(h->dut, initial->csr.mip);
    // No commit/trap slot is valid: run only input synchronization checkers,
    // without executing an instruction or consuming an architectural event.
    if (h->checker->step() != DiffTestChecker::STATE_OK)
      return error(h, RTL_DIFFTEST_ERROR, "initial external-input synchronization failed", true);
    h->checker->proxy->sync();
    if (h->checker->proxy->compare(&h->dut) || h->checker->proxy->state.pc != initial->pc)
      return error(h, RTL_DIFFTEST_INVALID, "reference did not preserve the supplied initial state", true);
    h->checker->set_has_commit();
    h->initialized = true;
    return RTL_DIFFTEST_OK;
  } catch (const std::exception &e) {
    return error(h, RTL_DIFFTEST_ERROR, e.what(), true);
  } catch (...) {
    return error(h, RTL_DIFFTEST_ERROR, "state initialization failed", true);
  }
}

extern "C" int rtl_difftest_step(rtl_difftest_handle *h, const rtl_difftest_event *event,
                                 const rtl_difftest_state *post) {
  if (!h || h != active)
    return RTL_DIFFTEST_INVALID;
  if (!event || !post || event->struct_size != sizeof(*event))
    return error(h, RTL_DIFFTEST_INVALID, "invalid event structure size or state pointer");
  if (!h->initialized || h->finished || h->failed)
    return error(h, RTL_DIFFTEST_INVALID, "step requires an initialized, unfinished, nonfailed checker");
  const auto vec_op = vector_opcode(event->instruction);
  if (int status = validate_event(h, *event, *post, vec_op))
    return status;
  const unsigned skip = event->flags & skip_mask;
  try {
    h->recent.push_back(*event);
    h->recent.back().vec_stores = nullptr; // Caller owns the beat array.
    h->next_pc = post->pc;
    if (h->recent.size() > 16)
      h->recent.pop_front();
    h->sequence = event->sequence;
    h->has_sequence = true;
    if (event->pc != h->checker->proxy->state.pc)
      return mismatch(h, "event_pc", event->pc, h->checker->proxy->state.pc);
    h->dut = {};
    copy_state(*post, h->dut.regs);
    set_external_interrupts(h->dut, post->csr.mip);
    h->dut.trap.cycleCnt = event->cycle;
    h->dut.trap.pc = event->pc;
    h->dut.trap.instrCnt = h->stats.commits;
    for (uint32_t i = 0; i < event->vec_store_count; ++i) {
      const auto &beat = event->vec_stores[i];
      DifftestStoreEvent probe{};
      probe.valid = probe.vecNeedSplit = 1;
      probe.pc = event->pc;
      probe.addr = beat.addr;
      probe.data = beat.data;
      probe.highData = beat.high_data;
      probe.mask = beat.mask;
      probe.eew = beat.eew;
      probe.offset = beat.offset;
      if (h->checker->record_store(probe) != DiffTestChecker::STATE_OK)
        return error(h, RTL_DIFFTEST_ERROR, context(h, "vector StoreRecorder failed"), true);
    }
    if (event->kind == RTL_DIFFTEST_COMMIT) {
      auto &commit = h->dut.commit[0];
      commit.valid = 1;
      commit.pc = event->pc;
      commit.instr = event->instruction;
      commit.nFused = event->n_fused;
      // skip_one advances by the length of the final device access.
      const auto instruction = skip && event->n_fused ? event->fused_instruction : event->instruction;
      commit.isRVC = (instruction & 3) != 3;
      commit.skip = skip != 0;
      commit.rfwen = event->write_kind == RTL_DIFFTEST_WRITE_INT;
      commit.fpwen = event->write_kind == RTL_DIFFTEST_WRITE_FP;
      commit.vecwen = (event->vec_writes & ~1u) != 0;
      commit.v0wen = event->vec_writes & 1;
      commit.wdest = event->vec_writes ? (instruction >> 7) & 31 : event->destination;
      commit.isLoad = vec_op == 0x07;
      commit.isStore = event->stores[0].mask || vec_op == 0x27;
      // Keep the two translations separate for a store crossing a page boundary.
      for (unsigned i = 0; i < CONFIG_DIFF_STORE_WIDTH && event->stores[i].mask; ++i) {
        const auto &store = event->stores[i];
        auto &probe = h->dut.store[i];
        probe.valid = 1;
        probe.pc = event->pc;
        probe.addr = store.addr;
        probe.data = store.data;
        probe.mask = store.mask;
        probe.wLine = store.w_line;
      }
      h->dut.lrsc.valid = bool(event->flags & RTL_DIFFTEST_SC_VALID);
      h->dut.lrsc.success = bool(event->flags & RTL_DIFFTEST_SC_SUCCESS);
    } else {
      auto &arch = h->dut.event;
      arch.valid = 1;
      arch.exceptionPC = event->pc;
      arch.exceptionInst = event->instruction;
      if (event->kind == RTL_DIFFTEST_EXCEPTION)
        arch.exception = event->cause;
      else {
        arch.interrupt = event->cause;
        arch.irToVS = post->hcsr.virt_mode;
        arch.irToHS = !arch.irToVS && post->csr.privilege_mode == 1;
      }
    }
    const int result = h->checker->step();
    if (result == DiffTestChecker::STATE_ERROR && h->checker->get_store_mismatch().dut.valid)
      return describe_store_mismatch(h, h->checker->get_store_mismatch());
    if (result == DiffTestChecker::STATE_DIFF)
      return describe_mismatch(h);
    if (result != DiffTestChecker::STATE_OK)
      return error(h, RTL_DIFFTEST_ERROR,
                   context(h, "shared checker returned runtime status " + std::to_string(result)), true);
    if (post->pc != h->checker->proxy->state.pc)
      return mismatch(h, "next_pc", post->pc, h->checker->proxy->state.pc);
    if (h->checker->proxy->get_status() != 0)
      return error(h, RTL_DIFFTEST_ERROR, context(h, "reference terminated unexpectedly"), true);
    if (event->kind == RTL_DIFFTEST_COMMIT)
      h->stats.commits += 1 + event->n_fused;
    else if (event->kind == RTL_DIFFTEST_EXCEPTION)
      ++h->stats.exceptions;
    else
      ++h->stats.interrupts;
    if (skip == RTL_DIFFTEST_SKIP_MMIO)
      ++h->stats.mmio_skips;
    if (skip == RTL_DIFFTEST_SKIP_COUNTER)
      ++h->stats.counter_skips;
    if (event->kind == RTL_DIFFTEST_COMMIT && (event->stores[0].mask || event->vec_store_count))
      ++h->stats.stores;
    return RTL_DIFFTEST_OK;
  } catch (const std::exception &e) {
    return error(h, RTL_DIFFTEST_ERROR, e.what(), true);
  } catch (...) {
    return error(h, RTL_DIFFTEST_ERROR, "shared checker execution failed", true);
  }
}

extern "C" int rtl_difftest_sbuffer(rtl_difftest_handle *h, uint64_t address, const uint8_t *data, uint64_t mask) {
  if (!h || h != active)
    return RTL_DIFFTEST_INVALID;
  if (!h->initialized || h->finished || h->failed)
    return error(h, RTL_DIFFTEST_INVALID, "Sbuffer writes require an initialized, active checker");
  auto &probe = h->dut.sbuffer[0];
  constexpr size_t bytes = sizeof(probe.data);
  if (!data || !mask || address % bytes || address < h->ram_base || bytes > h->ram_size ||
      address - h->ram_base > h->ram_size - bytes)
    return error(h, RTL_DIFFTEST_INVALID, "Sbuffer write requires a masked, aligned RAM line");
  try {
    probe.valid = 1;
    probe.addr = address;
    memcpy(probe.data, data, bytes);
    probe.mask = mask;
    if (h->checker->step_sbuffer() != DiffTestChecker::STATE_OK)
      return error(h, RTL_DIFFTEST_ERROR, "Sbuffer checker failed", true);
    ++h->stats.sbuffer_writes;
    return RTL_DIFFTEST_OK;
  } catch (const std::exception &e) {
    return error(h, RTL_DIFFTEST_ERROR, e.what(), true);
  } catch (...) {
    return error(h, RTL_DIFFTEST_ERROR, "Sbuffer update failed", true);
  }
}

extern "C" int rtl_difftest_finish(rtl_difftest_handle *h, rtl_difftest_stats *stats) {
  if (!h || h != active || !stats)
    return RTL_DIFFTEST_INVALID;
  *stats = h->stats;
  if (h->failed)
    return RTL_DIFFTEST_ERROR;
  if (!h->initialized || !(h->stats.commits + h->stats.exceptions + h->stats.interrupts))
    return error(h, RTL_DIFFTEST_INVALID, "finish requires initialization and at least one checked transition");
  h->finished = true;
  return RTL_DIFFTEST_OK;
}

extern "C" const char *rtl_difftest_last_error(rtl_difftest_handle *h) {
  return h && h == active ? h->error.c_str() : "invalid embedded DiffTest handle";
}

extern "C" void rtl_difftest_destroy(rtl_difftest_handle *h) {
  if (h && h == active) {
    active = nullptr;
    delete h;
    goldenmem_finish();
  }
}
