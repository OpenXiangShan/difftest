# FAST reference and fork checking

Fork checking accelerates differential testing by running a FAST REF ahead of multiple SLOW checkers that verify separate execution segments in parallel. Linux copy-on-write (COW) snapshots preserve each segment's starting REF state without eagerly copying its memory; pages are copied only when written. XDMA packets remain shared between processes. Segment results become trusted in execution order, so a segment is accepted only after all preceding segments pass.

- **Receiver / supervisor:** Receives XDMA packets into the shared pool, manages REF processes and accepts segment results in order. Final Good Trap requires the trusted segments to cover the entire run.
- **FAST leader:** Advances NEMU in batches using DUT commits and synchronization events, without full register comparison. It periodically forks a SLOW checker and records endpoint state/store hashes and execution position for comparison. FAST-only can report DUT Good Trap, but does not establish checked equivalence.
- **SLOW checkers:** Each replays one segment from its snapshot and runs the existing DUT checks. Passing DUT checks and matching endpoint hashes and execution position allow the segment to become trusted. If DUT checks pass but the endpoint differs from FAST, the supervisor waits until the starting prefix is trusted, stops the old FAST leader, discards later segments and promotes this SLOW process to FAST at its verified endpoint. A DUT mismatch from a trusted starting state terminates execution with diagnostics.

Fork currently supports one core over XDMA, including multiple DMA channels. Profiles with checker queues that require history migration are rejected. Shared packets remain available until their readers finish; a full pool applies backpressure.

## Build options

Generate normal FPGA headers first and rebuild when changing build flags. NEMU requires `CONFIG_FAST_REF`; fork also requires enabled store hashing.

| Option | Purpose |
|---|---|
| `FPGA=1` | Build for FPGA execution. |
| `DIFFTEST_FAST_REF=1` | Enable runtime selection of SLOW or FAST. |
| `DIFFTEST_FORK_REF=1` | Enable fork checking; requires `DIFFTEST_FAST_REF=1` and `USE_THREAD_MEMPOOL=1`. |
| `USE_THREAD_MEMPOOL=1` | Enable the XDMA receive pool. |
| `DIFFTEST_PERFCNT=1` | Print performance statistics. |

## Runtime options

| Argument | Default | Purpose |
|---|---|---|
| `--ref-mode slow\|fast\|fork` | `fork` when compiled with FORK_REF, otherwise `slow` | Select REF execution mode. |
| `--ref-fork-interval SECONDS` | `1` | Fork interval; `0` checks the entire run as one segment. Independent of LightSSS `--fork-interval`. |
| `--packet-pool-log2 N` | `22` | Allocate `2^N` shared packet slots for fork mode; 3 GiB with 768-byte packets. |

```bash
make fpga-build FPGA=1 DIFFTEST_FAST_REF=1 DIFFTEST_FORK_REF=1 USE_THREAD_MEMPOOL=1
./build/fpga-host --ref-mode fork --ref-fork-interval 1 --packet-pool-log2 22 <normal arguments>
```

`FAST PerfCnt` reports speculative FAST completion before the SLOW drain. On success, `SLOW PerfCnt` uses the last trusted segment's instruction/cycle counts and the global runtime, including the drain. These reports show execution counts, IPC, runtime and speed. On a DUT mismatch, the failing SLOW waits for its predecessors to pass, then prints its own report and commit history before execution stops; failures from discarded snapshots are not reported as authoritative.

`--ila-size N` (default `0`, disabled) limits DUT cycles ahead of the SLOW-checked base, which Host advances after successful checking.

Instruction-budget endpoints drain the verified prefix while remaining `EXCEED` (host exit 1); they are not GoodTrap or workload completion.

## FORK checkpoints

Add `--take-cpt=SPEC` in `--ref-mode fork` with a FastREF shared library exporting `difftest_trigger_checkpoint` (with single-file PMEM zstd support) to capture restorable checkpoints without writing images during normal execution.

### Usage modes

`--take-cpt=[instr:|cycle:](N|-N[,-N]...)` supports 4 forms (2 target modes x 2 units). The default unit is retired DUT instructions (`instr:`), and all numbers accept `K`, `M`, or `B` suffixes:

| Mode | Argument | Behavior |
|---|---|---|
| Instruction grid (default) | `--take-cpt=50M` or `--take-cpt=instr:50M` | Keep the last `FPGA_CPT_KEEP` multiples of `50M` retired instructions at or before the verified stop. |
| Cycle grid | `--take-cpt=cycle:2M` | Keep the last `FPGA_CPT_KEEP` multiples of `2M` DUT cycles at or before the verified stop. |
| Instruction offsets | `--take-cpt=-1K,-2K,-10K` or `--take-cpt=instr:-1K,-2K,-10K` | Capture up to `FPGA_CPT_KEEP` points measured backward from the verified stop (`stop - 10K`, `stop - 2K`, `stop - 1K` instructions). |
| Cycle offsets | `--take-cpt=cycle:-1K,-2K,-10K` | Same as above, measured backward in DUT cycles from the verified stop. |

```bash
# Capture the last 10 checkpoints on a 50M-instruction grid if a failure occurs
./build/fpga-host -i workload.bin --ref-mode fork --take-cpt=50M

# Capture fine-grained checkpoints 1K, 2K, and 10K instructions before a failure
./build/fpga-host -i workload.bin --ref-mode fork --take-cpt=-1K,-2K,-10K

# Capture checkpoints at a fixed instruction budget (-I takes an integer count)
./build/fpga-host -i workload.bin --ref-mode fork -I 3000000000 --take-cpt=50M
```

### Environment variables

| Variable | Default | Max | Purpose |
|---|---:|---:|---|
| `FPGA_CPT_KEEP` | `10` | `32` | Number of grid checkpoints to keep, or maximum number of relative offsets. |
| `FPGA_CPT_WRITERS` | `2` | `32` | Maximum concurrent copy-on-write image writer processes during export. |

### Behavior and output

- **When export runs:** Triggered on DiffTest mismatch, a terminal failure observable by the FPGA host, or a bounded instruction stop (`-I` / `EXCEED`). Skipped on `Good Trap` or external `SIGINT`/`SIGTERM` before export begins (a second signal force-exits and may leave partial temporary files).
- **Runtime retention:** The receiver records a private RefDriveTrace alongside FAST and SLOW (an explicit `--dump-refdrive-trace=DIR` keeps the full trace). At most `keep + 2` accepted checkpoint bases remain live after trimming (excluding in-flight checkers and export writers), while older checkers and private trace chunks are released. History metadata holds up to 1024 retained segment boundaries; reaching the limit logs `[HISTORY_PRESSURE]`, terminates the FORK run with a `MISMATCH` verdict (host exit 1), and attempts to export checkpoints from the verified prefix.
- **Stop-time replay & logs:** On stop, one retained checker replays from its verified boundary (or the supervisor replays from boot), forks bounded COW writers at selected windows, validates state and store hashes for each complete replayed segment, and atomically renames each completed image into the directory printed by `[HISTORY_INIT]`. Each target selects the first window reaching it and logs `[HISTORY_PRECISION]` (window rounding is logged, not rejected). Duplicate windows and M-mode targets are skipped; any offset `>= stop` marks export incomplete while still publishing remaining valid targets. `[HISTORY_FINISH]` reports `selected` and `published` counts separately from the FORK verdict.
