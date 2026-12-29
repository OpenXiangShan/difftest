# Embedded RTL DiffTest checker

gem5 decodes and executes instructions and supplies architectural transitions.
The library converts each transition into existing DiffTest probes.
`Difftest` runs the instruction, store, trap, LR/SC and external interrupt checkers.
`RefProxy` drives NEMU and compares the resulting scalar, hypervisor and vector state.

## Build

Run from the DiffTest root on x86-64 Linux. Tested with GNU Make 4.3,
G++ 13.3 (C++17), JDK 21, Mill 0.12.17, Scala 2.13.18 and
`cc.xiangshan` Chisel 7.16.0-xiangshan-1. Mill resolves Scala and Chisel.

```sh
make embedded-lib -j4
nm -D --defined-only build/embedded/librtl_difftest_embed.so
```

The private Mill project in `build/embedded/profile-root` generates the C++
state from [the RV64GCVH profile](profile.json). No RTL simulator is required.

## Use the C ABI

Include [rtl_difftest.h](rtl_difftest.h). All functions use the
`rtl_difftest_` prefix. Zero-initialize the configuration and each event.

1. Check `get_abi_version()` against `RTL_DIFFTEST_ABI_VERSION` (v5).
   Rebuild the host, library and REF together. The state is 1,376 bytes and the event is 128 bytes on x86-64.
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

### Hypervisor state

Supply all 17 fields of `rtl_difftest_hcsr` in the order of the generated
`DiffHCSRState`. Use separate HS and VS banks even when `virt_mode` is set.
The S fields always describe the host bank. Supply architecturally visible
CSR values. The normal reset path starts with zero `hideleg`. The pinned
NEMU does not restore its internal delegation register on import of nonzero
`hideleg`. Initialization rejects a detected mismatch. Guest entry via
`mret`, banked CSR accesses and VS ECALL are covered by tests.

### Vector state and retirement

Use VLEN=128 and supply all 32 vector registers on every transition, including
scalar commits and traps. Each `vr[i]` holds the low and high 64-bit halves in
that order. Supply `vstart`, `vxsat`, `vxrm`, `vcsr`, `vl`, `vtype` and
`vlenb` (16). The native checker compares the full register file, including
inactive and tail lanes. Both sides must agree on agnostic values.

Retire a vector instruction once after its last micro-op. Aggregate architectural
destinations in `vec_writes` (bit 0 for v0). Use the usual scalar write metadata
for a scalar result such as the destination of `vsetvli`. Vector instructions
cannot use fusion or skips. A fault-only-first load that shortens VL without
taking a trap is one ordinary commit.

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
synchronizes the load result. Neither member may be an atomic or a counter access.

### Counter commits

Set `RTL_DIFFTEST_SKIP_COUNTER` alone for every legal, non-fused counter
commit. This covers CSRRW, CSRRS, CSRRC and their immediate forms on
`mcycle`, `minstret` and `mhpmcounter3`–`mhpmcounter31` in M-mode.
The aliases `0xc00`–`0xc1f` (including `time`) allow only CSRRS/CSRRC
with rs1=x0 or CSRRSI/CSRRCI with zimm=0. CSRRW and CSRRWI always write.
The reserved `0xb01`, counter controls, indirect CSRs and interrupt CSRs
are outside this skip class.

The runtime checks the REF's pre-commit privilege and, for lower-privilege
alias reads, the applicable `mcounteren`, `scounteren` and `hcounteren` bits.
Report faults as unflagged trap events so the REF checks the trap.
For rd=x0 supply `RTL_DIFFTEST_WRITE_NONE` and destination zero. Otherwise
supply `RTL_DIFFTEST_WRITE_INT` and the encoded rd. The native `skip_one`
advances the REF PC by four and copies only a nonzero rd from the DUT.
The REF does not execute the CSR instruction. The checker compares the
remaining state and next PC before incrementing both `stats.commits` and
`stats.counter_skips` once. Counter values, write effects and the returned
rd value are not independently verified. The next ordinary instruction
executes on the REF as usual.

### Store commits and Sbuffer writes

For each ordinary scalar RAM store, capture the bytes before store-buffer
merging and supply them to `step` at retirement. Fill `stores[2]` in access
order starting at slot zero. Each slot describes an 8-byte aligned physical
word. Mask bit `i` selects the byte at `addr + i` in bits `8*i + 7:8*i` of
`data`. Use each fragment's own translation when crossing a page. Leave unused
slots zero. MMIO, SC, AMO, fused commits, traps and skips carry no scalar fragments.

For `cbo.zero`, use only slot zero, with the translated 64-byte aligned
line address, `w_line = 1`, `mask = 0xff` and zero data. The native
`StoreRecorder` expands the whole line. Leave `w_line` zero otherwise.

For RVV stores, leave `stores` zero and supply `vec_store_count` ordered
`vec_stores` entries (up to 128). The caller owns the array until `step` returns.
Each entry describes a 16-byte aligned physical region. Mask bit i selects
byte i of the little-endian `data` and `high_data` pair. Set `eew` to the
data width in bytes (1, 2, 4 or 8), using SEW for indexed stores. Set `offset`
to the low four bits of the original access address, including for a split
access. Send only active bytes and use each page's actual translation.
The native `StoreRecorder` splits these probes into elements and then at
8-byte boundaries. An exception can carry earlier completed store probes from
the faulting vector instruction. Leave `vec_writes` zero on traps.

`StoreRecorder` queues the supplied fragments. On each instruction commit,
the native `StoreChecker` compares queued fragments with NEMU in FIFO order.
Fragments received on an exception wait for the next commit. A missing probe
can cause a mismatch on a later store or go undetected at the end of a run.

A retired store with at least one active byte adds one to `stats.stores`
regardless of the number of probes. Fully masked stores, zero-length stores
and completed fragments of a faulting instruction add zero.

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
classification. The profile compares GPRs, FPRs, CSRs, HCSRs, FCSR, the vector
registers and CSRs, and PC. A host can load a GCB memory image and check its
embedded restorer from the first instruction. The library does not parse
checkpoints. Full hypervisor checkpoint restore, complex guest faults,
hypervisor interrupt delegation, vector MMIO, independent load-data checks,
cache refill checks and TLB checks are outside this interface.

- Mark every SC with `RTL_DIFFTEST_SC_VALID` and set
  `RTL_DIFFTEST_SC_SUCCESS` only on success.
- Only integer MMIO loads/stores and the [counter commits](#counter-commits)
  above may be skipped.
- MSIP, MTIP and MEIP are external inputs. SSIP, STIP and SEIP remain
  checked CSR bits because software can also set them.

## Build the matching NEMU reference

Use the gem5 checkout paired with this adapter. From the parent directory
of both repositories, provide a NEMU checkout with the Git objects pinned
in `gem5/util/nemu_ref/lock.json` and its resource dependencies.

```sh
python3 gem5/util/nemu_ref/build.py --variant rtl --source /path/to/NEMU \
    --output /tmp/nemu-hv --jobs 4
export RTL_DIFFTEST_REF=/tmp/nemu-hv/rtl/riscv64-nemu-interpreter-so
```

Choose a fresh output directory for each build. The explicit RTL variant
inherits gem5's single-hart normal configuration. It keeps H, V, VCSR and
FCSR, uses the RTL SC-failure protocol, enables REF status and permits
misaligned vector accesses on a DUT that traps misaligned scalars.
It retains the private-memory cleanup hook and pairing marker
`RTL_DIFFTEST_REF_PROFILE = 0x48565631`. The loader checks that marker,
`DIFFTEST_REG_SIZE` and required entry points before initializing NEMU.
The pinned non-LightQS REF exports a two-argument `difftest_regcpy`.
A legacy library of the same size has different LR/SC semantics.
