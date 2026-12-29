#ifndef RTL_DIFFTEST_EMBEDDED_H
#define RTL_DIFFTEST_EMBEDDED_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RTL_DIFFTEST_ABI_VERSION 5u
#define RTL_DIFFTEST_REF_PROFILE 0x48565631u

#if defined(__GNUC__)
#define RTL_DIFFTEST_API __attribute__((visibility("default")))
#else
#define RTL_DIFFTEST_API
#endif

/* Direct RV64 counters only. 0xb01 is reserved. Counter values and write
 * effects are outside the state ABI. */
static inline int rtl_difftest_counter_access(uint32_t instruction) {
  const unsigned csr = instruction >> 20, funct3 = (instruction >> 12) & 7;
  if ((instruction & 0x7f) != 0x73 || !(funct3 & 3))
    return 0;
  return (csr >= 0xc00 && csr <= 0xc1f) || csr == 0xb00 || (csr >= 0xb02 && csr <= 0xb1f);
}

/* Only CSRRS/CSRRC and their immediate forms suppress a zero-source write. */
static inline int rtl_difftest_counter_read(uint32_t instruction) {
  return rtl_difftest_counter_access(instruction) && (instruction & (2u << 12)) && ((instruction >> 15) & 31) == 0;
}

/* Encoding eligibility only. The caller must also check commit and privilege.
 * The user counter aliases are read-only even in M-mode. */
static inline int rtl_difftest_counter_skippable(uint32_t instruction) {
  return (instruction >> 20) >= 0xc00 ? rtl_difftest_counter_read(instruction)
                                      : rtl_difftest_counter_access(instruction);
}

typedef struct rtl_difftest_handle rtl_difftest_handle;

/* Match gem5 structure braces in both copies of the shared ABI. */
/* clang-format off */
enum rtl_difftest_status
{
  RTL_DIFFTEST_OK = 0,
  RTL_DIFFTEST_MISMATCH = 1,
  RTL_DIFFTEST_INVALID = 2,
  RTL_DIFFTEST_UNSUPPORTED = 3,
  RTL_DIFFTEST_ERROR = 4
};

enum rtl_difftest_event_kind
{
  RTL_DIFFTEST_COMMIT = 0,
  RTL_DIFFTEST_EXCEPTION = 1,
  RTL_DIFFTEST_INTERRUPT = 2
};

enum rtl_difftest_write_kind
{
  RTL_DIFFTEST_WRITE_NONE = 0,
  RTL_DIFFTEST_WRITE_INT = 1,
  RTL_DIFFTEST_WRITE_FP = 2
};

enum rtl_difftest_event_flags
{
  RTL_DIFFTEST_SKIP_MMIO = 1u << 0,
  RTL_DIFFTEST_SKIP_COUNTER = 1u << 1, /* Single committed counter read, write or read-modify-write. */
  RTL_DIFFTEST_SC_VALID = 1u << 2,
  RTL_DIFFTEST_SC_SUCCESS = 1u << 3
};

typedef struct
{
  uint32_t abi_version;
  uint32_t struct_size;
  const char *reference_so;
  uint64_t ram_base;
  uint64_t ram_size;
} rtl_difftest_config;

typedef struct
{
  uint64_t privilege_mode;
  uint64_t mstatus, sstatus, mepc, sepc, mtval, stval;
  uint64_t mtvec, stvec, mcause, scause, satp, mip, mie;
  uint64_t mscratch, sscratch, mideleg, medeleg;
} rtl_difftest_csr;

typedef struct
{
  uint64_t virt_mode, mtval2, mtinst, hstatus, hideleg, hedeleg, hcounteren;
  uint64_t htval, htinst, hgatp, vsstatus, vstvec, vsepc, vscause, vstval, vsatp, vsscratch;
} rtl_difftest_hcsr;

typedef struct
{
  uint64_t gpr[32];
  uint64_t fpr[32];
  rtl_difftest_csr csr;
  uint64_t pc;
  rtl_difftest_hcsr hcsr;
  uint64_t vr[32][2]; /* Low then high 64 bits of each register. */
  uint64_t vstart, vxsat, vxrm, vcsr, vl, vtype, vlenb;
  uint64_t fcsr;
} rtl_difftest_state;

typedef struct
{
  uint64_t addr;  /* Physical address aligned to 8 bytes. */
  uint64_t data;  /* Little-endian bytes in their addressed lanes. */
  uint8_t mask;   /* Zero marks an unused slot. */
  uint8_t w_line; /* Native whole-line zero store. */
} rtl_difftest_store;

typedef struct
{
  uint64_t addr; /* Physical address aligned to 16 bytes. */
  uint64_t data, high_data;
  uint16_t mask;
  uint8_t eew;    /* Data element width in bytes. */
  uint8_t offset; /* Low four address bits of the first element. */
} rtl_difftest_vec_store;

typedef struct
{
  uint32_t struct_size;
  uint32_t kind;
  uint64_t sequence;
  uint64_t cycle;
  uint64_t pc;
  uint32_t instruction;
  uint32_t flags;
  uint32_t write_kind;
  uint32_t destination;
  uint64_t cause;
  /* Additional instructions in this commit (0 or 1). PC and instruction
   * describe the first member, write metadata describes the last. */
  uint32_t n_fused;
  uint32_t fused_instruction;
  rtl_difftest_store stores[2]; /* In access order, before merging. */
  uint32_t vec_writes;          /* Bit i marks an architectural write to vi. */
  uint32_t vec_store_count;
  /* In access order. Borrowed only for the duration of step(). */
  const rtl_difftest_vec_store *vec_stores;
} rtl_difftest_event;

typedef struct
{
  uint64_t commits; /* Architectural instructions, including fused members. */
  uint64_t exceptions;
  uint64_t interrupts;
  uint64_t mmio_skips;
  uint64_t counter_skips;
  uint64_t stores; /* Retired stores, counting a split access once. */
  uint64_t sbuffer_writes;
} rtl_difftest_stats;
/* clang-format on */

RTL_DIFFTEST_API uint32_t rtl_difftest_get_abi_version(void);
RTL_DIFFTEST_API const char *rtl_difftest_build_info(void);
RTL_DIFFTEST_API int rtl_difftest_create(const rtl_difftest_config *config, rtl_difftest_handle **handle, char *error,
                                         size_t error_size);
/* Load RAM before initialization. The library copies the supplied bytes. */
RTL_DIFFTEST_API int rtl_difftest_load_memory(rtl_difftest_handle *handle, uint64_t address, const void *data,
                                              size_t size);
/* Initial state is strictly before the first checked instruction. */
RTL_DIFFTEST_API int rtl_difftest_initialize(rtl_difftest_handle *handle, const rtl_difftest_state *initial_state);
/* post_state.pc is the next PC after this single transition. */
RTL_DIFFTEST_API int rtl_difftest_step(rtl_difftest_handle *handle, const rtl_difftest_event *event,
                                       const rtl_difftest_state *post_state);
/* Completed 64-byte line write. Does not advance the reference. */
RTL_DIFFTEST_API int rtl_difftest_sbuffer(rtl_difftest_handle *handle, uint64_t address, const uint8_t *data,
                                          uint64_t mask);
RTL_DIFFTEST_API int rtl_difftest_finish(rtl_difftest_handle *handle, rtl_difftest_stats *stats);
RTL_DIFFTEST_API const char *rtl_difftest_last_error(rtl_difftest_handle *handle);
RTL_DIFFTEST_API void rtl_difftest_destroy(rtl_difftest_handle *handle);

#ifdef __cplusplus
}
#endif

#endif
