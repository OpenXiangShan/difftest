# Embedded RTL DiffTest checker

gem5 decodes and executes instructions and supplies architectural transitions.
The library converts each transition into existing DiffTest probes.
`Difftest` runs the instruction, store, trap, LR/SC and external interrupt checkers.
`RefProxy` drives NEMU and compares the resulting scalar state.

## Build

Run from the DiffTest root on x86-64 Linux. Tested with GNU Make 4.3,
G++ 13.3 (C++17), JDK 21, Mill 0.12.17, Scala 2.13.18 and
`cc.xiangshan` Chisel 7.16.0-xiangshan-1. Mill resolves Scala and Chisel.

```sh
make embedded-lib -j4
nm -D --defined-only build/embedded/librtl_difftest_embed.so
```

The private Mill project in `build/embedded/profile-root` generates the C++
state from [the scalar profile](profile.json). No RTL simulator is required.

## Use the C ABI

Include [rtl_difftest.h](rtl_difftest.h). All functions use the
`rtl_difftest_` prefix. Zero-initialize the configuration and each event.

1. Check `get_abi_version()` against `RTL_DIFFTEST_ABI_VERSION` (v3).
   Rebuild both the host and library because the event and statistics grew.
   `build_info()` describes the compiled profile.
2. Set `abi_version`, `struct_size = sizeof(config)`, `reference_so` to the
   REF path below, `ram_base = 0x80000000` and a nonzero byte count in
   `ram_size`. Call `create` with a handle output and an error buffer.
3. Copy RAM chunks with `load_memory` using guest physical addresses. Call
   `initialize` once with the full state **before** the first instruction.
4. Call `step` once per commit, exception or interrupt. Set `struct_size` to
   `sizeof(event)`, increase `sequence` strictly and supply the event PC and
   full post-state including the next PC. For traps, use the cause number
   without the interrupt bit and leave write metadata and flags zero.
5. Call `finish` for statistics after at least one checked transition.
   The host determines workload success. Always `destroy` the handle.

Check every status. On failure, read the creation buffer or copy
`last_error(handle)` before destroying the handle. Invalid event metadata
can be corrected before the REF advances. A mismatch or execution error
ends the run. Mismatch diagnostics include up to 16 recent transitions.

### Fused commits

For two integer operations or loads retired together, call `step` once.
Set `n_fused = 1`, supply the first PC and instruction, and put the second
encoding in `fused_instruction`. Write metadata describes the last member.
Supply the full state and next PC after both instructions. Leave both fusion
fields zero for single instructions, exceptions and interrupts.

The native `nFused` checker advances the REF twice and compares once.
A result overwritten inside the pair is invisible to that comparison.
The pair uses one `sequence` number and adds two to `stats.commits`.
Only an address calculation followed by an integer MMIO load may use
`RTL_DIFFTEST_SKIP_MMIO`. The REF executes the first instruction and
synchronizes the load result. Keep atomics and counter reads separate.

### Store commits and Sbuffer writes

For each ordinary scalar RAM store, capture the bytes before store-buffer
merging and supply them to `step` at retirement. Fill `stores[2]` in access
order starting at slot zero. Each slot describes an 8-byte aligned physical
word. Mask bit `i` selects the byte at `addr + i` in bits `8*i + 7:8*i` of
`data`. Use each fragment's own translation when crossing a page. Leave unused
slots zero. MMIO, SC, AMO, fused commits, traps and skips carry no fragments.

`StoreRecorder` and `StoreChecker` compare the fragments with NEMU during the
same step. The REF queue must then be empty, even on the last instruction.
A later overwrite cannot hide a mismatch. A split store adds one to
`stats.stores`.

Between `initialize` and `finish`, call `sbuffer` once per successful line
write completion. Supply a 64-byte aligned physical address, 64 bytes of
data and a nonzero byte mask. `SbufferChecker` updates a private Golden Memory
image seeded by `load_memory`. This increments `stats.sbuffer_writes` without
advancing NEMU or the event sequence. Merging and outstanding requests can
make the two counts differ.
The checker does not independently verify merging or cache refills.

## Scope

One active handle per process, one core and one commit slot. Serialize all
calls. The host owns signals, scheduling, instruction selection and device
classification. The scalar profile compares GPRs, FPRs, CSRs, FCSR and PC.
Vector and hypervisor state, checkpoint restore, load-data checks, cache
refill checks and TLB checks are outside this interface.

- Mark every SC with `RTL_DIFFTEST_SC_VALID` and set
  `RTL_DIFFTEST_SC_SUCCESS` only on success.
- Only integer MMIO loads/stores and read-only counter accesses with a zero
  source may be skipped. Supply the encoded destination for a read. The
  checker synchronizes only that destination and compares the remaining state.
- MSIP, MTIP and MEIP are external inputs. SSIP, STIP and SEIP remain
  checked CSR bits because software can also set them.

## Build the matching NEMU reference

Use Bash on x86-64 Linux with Git, GNU Make, GCC/G++ (C++17), Flex, Bison,
and the zlib and zstd development headers. This builds a private copy in a
fresh directory. Both Make invocations disable NEMU's automatic commit hook.

```bash
ref_dir=$(mktemp -d)
(
  set -eu
  cd "$ref_dir"
  checkout_ref_source() {
    git init -q "$1"
    git -C "$1" fetch -q --depth=1 "https://github.com/$2.git" "$3"
    git -C "$1" checkout -q --detach FETCH_HEAD
  }
  checkout_ref_source . OpenXiangShan/NEMU d30fff1ece9e0480146caf504660a0239b994eef
  checkout_ref_source resource/softfloat/repo ucb-bar/berkeley-softfloat-3 b51ef8f3201669b2288104c28546fc72532a1ea4
  checkout_ref_source resource/gcpt_restore OpenXiangShan/LibCheckpointAlpha c5c2fef74133fb2b8ef8642633f60e0996493f29
  checkout_ref_source resource/LibCheckpoint OpenXiangShan/LibCheckpoint 2115c400af664ba06c57114db39a777ee7e5f1d0
  checkout_ref_source resource/nanopb nanopb/nanopb 5b070b65ae53f72c5e9b5050519933bcd4cc0eff

  export NEMU_HOME="$PWD"
  cfg=configs/rtl-embedded_defconfig
  cp configs/riscv64-gem5-ref_defconfig "$cfg"
  for key in RVV RVH DIFFTEST_CHECK_VCSR DIFFTEST_CHECK_SDTRIG DIFFTEST_REF_FOR_GEM5 \
      RV_AME MULTICORE_DIFF ENABLE_MEM_DEDUP RV_SMRNMI RV_SMDBLTRP RV_SSDBLTRP \
      MDT_INIT CC_LTO STORE_LOG RV_SV39; do
    sed -i -E "/^(# )?CONFIG_${key}(=| )/d" "$cfg"
    echo "# CONFIG_${key} is not set" >> "$cfg"
  done
  for pair in DIFFTEST_CHECK_FCSR=y REF_STATUS=y MSIZE=0x200000000 RV_SV48=y \
      RV_SMSTATEEN=y RV_ZACAS=y RV_ZFA=y TVAL_EX_II=y; do
    sed -i -E "/^(# )?CONFIG_${pair%%=*}(=| )/d" "$cfg"
    echo "CONFIG_$pair" >> "$cfg"
  done
  cat > src/isa/riscv64/difftest/embedded_profile.c <<'EOF'
#include <isa.h>
#include <stddef.h>
#include <memory/paddr.h>
#include <sys/mman.h>
#if defined(CONFIG_RVV) || defined(CONFIG_RVH) || defined(CONFIG_DIFFTEST_REF_FOR_GEM5)
#error "Scalar RTL synchronization required"
#endif
_Static_assert(offsetof(riscv64_CPU_state, difftest_state_end) -
               offsetof(riscv64_CPU_state, gpr) == 672, "Scalar reference layout");
const unsigned RTL_DIFFTEST_REF_PROFILE = 0x52564743u;
#if !defined(CONFIG_RV_SV48) || !defined(CONFIG_RV_SMSTATEEN)
#error "GCB requires Sv48 and Smstateen"
#endif
const unsigned RTL_DIFFTEST_REF_GCB_CAPABLE = 1u;
#if !defined(CONFIG_USE_MMAP) || defined(CONFIG_ENABLE_MEM_DEDUP)
#error "Reference must own its mmap RAM"
#endif
void difftest_close(void) {
  uint8_t *memory = get_pmem();
  if (memory && memory != MAP_FAILED) munmap(memory, MEMORY_SIZE);
  set_pmem(true, NULL);
}
EOF
  make git_commit= rtl-embedded_defconfig
  make git_commit= -j4
)
export RTL_DIFFTEST_REF="$ref_dir/build/riscv64-nemu-interpreter-so"
```

The profile marker identifies scalar RTL synchronization semantics. The GCB
marker advertises Sv48 and Smstateen to callers. The runtime checks the RAM
mapping through `get_pmem` at creation and polls `difftest_status` after each
step. Store checking requires both `difftest_store_commit` and
`store_queue_empty`. The `difftest_close` hook releases RAM before unloading.
Rebuild older references that lack any of these symbols.
