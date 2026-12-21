# DiffTest Build, Test & Debug

All commands run from the **project root** (the directory containing `difftest/`).

> For `DifftestConfig` letter meanings (e.g. `E`, `S`, `B`, `D`, …), see [hw-flow.md](hw-flow.md).

## 1. Environment Setup

```bash
export NOOP_HOME=$(pwd)
export WORKLOAD=$NOOP_HOME/ready-to-run/microbench.bin
export REF_SO=$NOOP_HOME/ready-to-run/riscv64-nemu-interpreter-so
```

---

## 2. Build & Run

> **Important:** run `make clean` before each build to avoid stale artifacts.

### 2.1 EMU (Verilator)

The most common software simulation path, using Verilator as the backend.

#### Build

```bash
make clean
make emu -j2
```

Optional build flags:

| Flag | Effect |
|------|--------|
| `NO_DIFF=1` | Compile without difftest support |
| `EMU_TRACE=1` | Enable VCD waveform dump support |
| `EMU_TRACE=fst` | Enable FST waveform dump support (smaller files) |
| `EMU_THREADS=<n>` | Multi-threaded Verilator simulation |
| `DIFFTEST_QUERY=1` | Enable Query DB (SQLite) support |
| `DIFFTEST_PERFCNT=1` | Enable performance counters |
| `MMA_BACKEND=cpu\|cuda` | Select the software MMA reference backend (default: `cpu`) |
| `MILL_ARGS="--difftest-config <CONFIG>"` | Set DifftestConfig (see [hw-flow.md](hw-flow.md)) |

Examples:

```bash
make clean && make emu NO_DIFF=1 EMU_TRACE=1 -j2
make clean && make emu MILL_ARGS="--difftest-config ESB" DIFFTEST_QUERY=1 -j2
make clean && make emu EMU_THREADS=2 -j2
```

#### Run

```bash
./build/emu -i $WORKLOAD --diff $REF_SO            # difftest with reference model
./build/emu -i $WORKLOAD --no-diff                  # without reference model
./build/emu -i $WORKLOAD --no-diff -C 10000         # limit to 10000 cycles
```

Native splitview for `./build/emu` is controlled by the generated make config:

```bash
make SPLITVIEW=1   # enable for emu builds
make SPLITVIEW=0   # disable for emu builds
```

When enabled and run directly in an interactive terminal, UART output and host logs are shown side by side in the split view. The same streams are also written asynchronously to `build/logs/uart.log`, `build/logs/host.log`, and a combined `build/logs/all.log` by default, and remaining buffered text is drained before normal shutdown completes. Use `--splitview-log=PATH` to write `uart.log`, `host.log`, and `all.log` under a custom directory. Finished interactive splitview sessions keep the final screen visible; press `q` or `Q` to leave. Non-interactive environments keep the normal linear output.

`fpga-host --no-diff` keeps DiffTest transport, decoding and trap detection while skipping REF initialization and comparison. Use the FPGA-host-only `--no-link` to disable the DiffTest output and receiver as well; it implies `--no-diff`. With the link disabled, the host cannot observe trap events or instruction/cycle limits from that stream; stop it with a signal. Existing FPGA commands that used `--no-diff` for free-running execution should use `--no-link`.

`fpga-host` uses the same build flag as the other targets: pass `SPLITVIEW=1` to enable splitview. At runtime, pass `--no-squash` to disable squash or `--squash-size=NUM` to set the maximum fused instruction count (`0`-`255`, default `255`). Use `--no-squash-after-instr=NUM` to begin with squash enabled and disable it after the specified committed-instruction count. `NUM` accepts an uppercase `K`, `M`, or `B` suffix, such as `6.67B`, and is rounded to the nearest instruction.

Pass `--xdma-batch-read` to `fpga-host` to batch local XDMA reads directly into the packet pool. Build with `USE_THREAD_MEMPOOL=1` and `DMA_CHANNELS=1`, and load an XDMA driver with C2H FIFO batch support, built with `POLLING=1` and loaded with `c2h_fifo_slots` in the range 2–512. The first read sets the packet size, and later reads request up to 32 packets.

Key runtime options:

| Option | Effect |
|--------|--------|
| `-i, --image=FILE` | Boot image path |
| `--diff=PATH` | Reference SO for differential testing |
| `--no-diff` | Keep DUT data transfer, decoding and trap detection; skip REF initialization and comparison (also supported by `fpga-host`) |
| `-C, --max-cycles=NUM` | Maximum simulation cycles |
| `--stuck-check=NUM` | Check instruction progress every N cycles (default: -1 for disabled) |
| `-I, --max-instr=NUM` | Maximum instructions |
| `-b, --log-begin=NUM` | Start logging at cycle N |
| `-e, --log-end=NUM` | Stop logging at cycle N |
| `-s, --seed=NUM` | Random seed |
| `--random-mem` | Fill memory from a `--seed`-initialized LFSR stream before loading the image |
| `--mma-cpu-threads=N` | Maximum workers in the shared CPU MMA service across DUT cores (default `1`). Asynchronous CPU builds use a standalone `difftest-mma-worker`; synchronous and CUDA builds ignore this option. |
| `--dump-wave` | Dump waveform (from `-b` cycle; requires `EMU_TRACE`) |
| `--wave-path=FILE` | Custom waveform output path |

### EMU with GRHSIM

Put the installed `grhsim` executable and a recent Clang with wide `_BitInt` support on `PATH`. From XiangShan, use the regular DPI-C configuration and a clean build directory when switching designs or simulators.

```bash
make emu GRHSIM=1 -j8
./build/emu -i "$WORKLOAD" --diff "$REF_SO"
```

`make grhsim` is shorthand for the build. `make test-grhsim -j8` builds and runs the bundled MicroBench with NEMU. Set `WITH_DRAMSIM3=1` and export `DRAMSIM3_HOME` to use DRAMsim3.

`make emu-mk GRHSIM=1` stops after C++ generation. DiffTest passes `build/rtl/SimTop.fir`, its common Verilog files, generated include directory and simulation defines to one `grhsim` invocation. Add external SV files, directories or file lists with `RTL_INCLUDE`. The emitted Makefile builds the model archive under `build/grhsim-compile/model`. To reuse a model generated separately, set `GRHSIM_MODEL_DIR` to its absolute directory and provide the matching DiffTest generated sources.

To use XiangShan's split SystemVerilog, run `make emu GRHSIM=1 CHISEL_TARGET=systemverilog -j8` in a clean build directory. DiffTest collects all `.sv` and `.v` files under `build/rtl`, including the RAM modules generated after firtool. Use a GRHSIM version supporting immediate assertions and mixed packed and array selections. The adapter recognizes either port layout when reusing a model.

The adapter drives one clock. Structural coverage and multithreaded simulation remain unsupported. Build parallelism is independent of simulation threading.

#### GRHSIM waveforms and snapshots

Use a GRHSIM installation that supports `--trace-fst`, `--snapshot`, `--cflags` and `--ldflags`. DiffTest queries these flags to compile the model and emulator and link libfst followed by system zlib (`-lz`). Install `zlib1g-dev` on Ubuntu. The standard build includes both debug interfaces. In a normal run no FST writer is opened and no memory transactions are recorded for snapshots. Pass `EMU_TRACE=0` or `EMU_SNAPSHOT=0` to omit a feature at build time. With an external model, match its flags and set `GRHSIM_FST_INCLUDE` to the directory containing `fstapi.h` and `GRHSIM_FST_LIB` to the libfst archive if the launcher is unavailable.

The following example runs the two-iteration CoreMark image, takes a single checkpoint and records a second waveform after restore.

```bash
image=ready-to-run/coremark-2-iteration.bin
ref=ready-to-run/riscv64-nemu-interpreter-so
GRHSIM_SNAPSHOT_CYCLE=150000 GRHSIM_SNAPSHOT_PATH="$PWD/build/guest.snapshot" \
  ./build/emu -i "$image" --diff "$ref" --enable-snapshot \
  --dump-wave -b 10000 -e 10003 --wave-path="$PWD/build/before.fst"
./build/emu -i "$image" --diff "$ref" --load-snapshot="$PWD/build/guest.snapshot" \
  --dump-wave-full -b 160000 -e 160003 --wave-path="$PWD/build/after.fst"
```

- `--dump-wave` samples after the falling edge in the inclusive model-cycle window. `--dump-wave-full` samples high then low after each evaluation, starting at twice the first captured cycle. A full trace starting at zero includes reset. FST contains ports and persistent state. Bound the window for large designs.
- `--enable-snapshot` starts a two-slot rolling history at the first commit and captures every `SNAPSHOT_INTERVAL` seconds of host time. The emulator writes the retained slots on normal program exit, including a cycle limit. A fixed path keeps the newest checkpoint. With `GRHSIM_SNAPSHOT_CYCLE` the emulator saves once at the end of that guest tick, writes immediately and stops recording DRAM traffic. An invalid or missed tick is an error. Guest ticks and the model's `cycleCnt` can differ.
- Default files under `$NOOP_HOME/build` include the timestamp and process ID. Use separate paths for waves, snapshots and inputs. The wave settings on the new command line apply after restore. Add `--enable-snapshot` when loading to capture another checkpoint.
- Restore trusted local snapshots using the same executable, image, flash, RAM, reference mode, SD card and memory configuration. The snapshot includes the SD card position. Keep the external files unchanged. With DRAMsim3 the emulator reconstructs the controller from timestamped requests and responses and checks the replay. History storage grows with the number of transactions and restore time grows with elapsed ticks.
- Snapshots target single-core, single-zone, single-buffer DPI-C DiffTest with linear RAM. Reference checking requires the KMHv2 NEMU shared object from `ready-to-run` revision `05f8ea68`. Its pending stores, LR/SC reservation and interrupt state use that revision's ABI. Runtime `--no-diff` supports checkpoints when used for both runs. Compile-time `NO_DIFF=1`, squash, fork, trace replay, footprint memory and MCSim are unsupported for snapshots. Memory mappings larger than 256 MiB require Linux `PAGEMAP_SCAN` in the headers and kernel.

### 2.2 simv (VCS Top with Verilator Backend)

Uses the VCS-style testbench interface with Verilator as the simulation engine.

#### Build

```bash
make clean
make simv VCS=verilator -j2
```

Optional build flags:

| Flag | Effect |
|------|--------|
| `NO_DIFF=1` | Compile without difftest support |
| `EMU_TRACE=fst` | Enable FST waveform dump support |
| `EMU_THREADS=<n>` | Multi-threaded simulation |
| `DIFFTEST_QUERY=1` | Enable Query DB (SQLite) support |
| `DIFFTEST_PERFCNT=1` | Enable performance counters |
| `MMA_BACKEND=cpu\|cuda` | Select the software MMA reference backend (default: `cpu`) |
| `SYNTHESIS=1` | Synthesis mode (no DPI-C difftest) |
| `DISABLE_DIFFTEST_RAM_DPIC=1` | Disable RAM DPI-C |
| `DISABLE_DIFFTEST_FLASH_DPIC=1` | Disable Flash DPI-C |
| `WORKLOAD_SWITCH=1` | Enable workload-list switching at runtime |
| `MILL_ARGS="--difftest-config <CONFIG>"` | Set DifftestConfig (see [hw-flow.md](hw-flow.md)) |

Examples:

```bash
make clean && make simv NO_DIFF=1 VCS=verilator -j2
make clean && make simv VCS=verilator EMU_TRACE=fst -j2
make clean && make simv VCS=verilator EMU_THREADS=2 -j2
make clean && make simv MILL_ARGS="--difftest-config <CONFIG>" DIFFTEST_PERFCNT=1 DIFFTEST_QUERY=1 VCS=verilator -j2
```

#### Run

```bash
./build/simv +workload=$WORKLOAD +diff=$REF_SO                    # difftest
./build/simv +workload=$WORKLOAD +no-diff +max-cycles=100000      # no diff, cycle limit
./build/simv +workload=$WORKLOAD +diff=$REF_SO +dump-wave         # dump waveform
```

Key runtime options:

| Option | Effect |
|--------|--------|
| `+workload=FILE` | Boot image path |
| `+diff=PATH` | Reference SO for differential testing |
| `+no-diff` | Keep DUT data transfer, decoding and trap detection; skip REF initialization and comparison |
| `+no-squash` | Disable squash |
| `+squash-size=NUM` | Set maximum fused instruction count (`0`-`255`, default `255`) |
| `+max-cycles=NUM` | Maximum simulation cycles |
| `+max-instrs=NUM` | Maximum instructions |
| `+ram_size=SIZE` | Simulation memory size, for example `8GB` / `128MB` |
| `+seed=NUM` | Random seed |
| `+random-mem` | Fill memory from a `+seed`-initialized LFSR stream before loading the workload |
| `+dump-wave` | Dump waveform (requires `EMU_TRACE=fst` at build) |
| `+b=NUM` | Start logging at cycle N |
| `+e=NUM` | Stop logging at cycle N |
| `+warmup_instr=NUM` | Warmup instructions before stat collection |
| `+workload-list=FILE` | Load workload list (requires `WORKLOAD_SWITCH=1` at build) |

### 2.3 FPGA Sim (FPGA Co-Simulation)

Co-simulation with FPGA host and Verilator testbench running in parallel.

#### Build

Build requires **three steps**: RTL generation, FPGA host build, and simv build.

```bash
# Step 1: Generate RTL with FPGA-suitable config
make clean
make sim-verilog MILL_ARGS="--difftest-config <CONFIG>" -j2

# Step 2: Build FPGA host tool
make -C difftest fpga-build FPGA=1 FPGA_SIM=1 DIFFTEST_PERFCNT=1

# Step 3: Build simv for co-simulation
make simv VCS=verilator WITH_CHISELDB=0 WITH_CONSTANTIN=0 FPGA_SIM=1
```

Optional flags for each step:

| Step | Flag | Effect |
|------|------|--------|
| Step 2 (fpga-build) | `USE_THREAD_MEMPOOL=1` | Enable thread memory pool for FPGA host |
| Step 2 (fpga-build) | `DIFFTEST_PERFCNT=1` | Enable performance counters |
| Step 2 (fpga-build) | `DIFFTEST_QUERY=1` | Enable Query DB (SQLite) support |
| Step 3 (simv) | `ASYNC_CLK_2N=1` | Enable async clock mode |
| Step 3 (simv) | `EMU_TRACE=fst` | Enable FST waveform dump support |

Example with thread pool, async clock, and waveform:

```bash
make -C difftest fpga-build FPGA=1 FPGA_SIM=1 USE_THREAD_MEMPOOL=1 DIFFTEST_PERFCNT=1
make simv VCS=verilator WITH_CHISELDB=0 WITH_CONSTANTIN=0 FPGA_SIM=1 ASYNC_CLK_2N=1 EMU_TRACE=fst
```

#### Run

```bash
bash difftest/scripts/fpga_sim/cosim.sh WORKLOAD=$WORKLOAD DIFF=$REF_SO
bash difftest/scripts/fpga_sim/cosim.sh WORKLOAD=$WORKLOAD DIFF=$REF_SO WAVE=1   # with waveform
bash difftest/scripts/fpga_sim/cosim.sh WORKLOAD=$WORKLOAD DIFF=$REF_SO RAM_SIZE=128MB SEED=1234 RANDOM_MEM=1
bash difftest/scripts/fpga_sim/cosim.sh WORKLOAD=$WORKLOAD DIFF=$REF_SO CPU_AXI_DELAY=8
bash difftest/scripts/fpga_sim/cosim.sh WORKLOAD=$WORKLOAD DIFF=$REF_SO FLASH=$BOOTROM CPU_AXI_DELAY=8
```

| Parameter | Effect |
|-----------|--------|
| `WORKLOAD=FILE` | Boot image path (required) |
| `DIFF=PATH` | Reference SO (required) |
| `FLASH=FILE` | Load the same boot ROM image into the RTL flash and reference model |
| `WAVE=1` | Enable waveform dump |
| `RAM_SIZE=SIZE` | Forward the RAM size to `fpga-host` and `simv`; must be MB-aligned for FPGA_SIM ConfigBar |
| `SEED=NUM` | Forward the random seed to `fpga-host` and `simv` |
| `RANDOM_MEM=1` | Enable random memory initialization in `fpga-host` and `simv` |
| `CPU_AXI_DELAY=NUM` | Set each channel's minimum to `max(1, NUM)` CPU AXI cycles (default `0`) |

In FPGA_SIM, `fpga-host` writes seed, RAM size in MB, and random-memory enable
to the XDMA ConfigBar. `cosim.sh` also passes matching plusargs to `simv`, so
the software memory image and simulated hardware memory start from the same
random contents.

Use `FLASH=FILE` when the selected FPGA configuration needs a non-default boot
ROM. The script passes the image to both `fpga-host -F` and the simulated RTL
through `+flash=`, keeping the DUT and reference boot instruction streams
identical.

`CPU_AXI_DELAY` is written through the same XDMA ConfigBar used on hardware.
The delay is sampled when each `AW`, `W`, `B`, `AR`, or `R` beat is accepted by
the delay module. The five channels use independent 64-entry FIFOs and preserve
FIFO order, while the DDR may still schedule outstanding IDs before their
responses enter the `B` or `R` FIFO. Each channel has a registered head, so even
`CPU_AXI_DELAY=0` incurs one CPU AXI clock cycle; for larger values, older beats
and downstream backpressure can extend the sampled minimum delay. A full FIFO
can accept a replacement beat in the same cycle that its head dequeues.
Program the delay while the CPU is held in host reset; the standard `fpga-host`
startup sequence does this before enabling CPU memory.

#### Precautions

- **Residual process check**: before every FPGA Sim run, check for leftover shared memory and processes:
  ```bash
  lsof /dev/shm/xdma_sim* 2>/dev/null
  ```
  If there is output, kill the listed PIDs and remove stale files (`rm -f /dev/shm/xdma_sim*`) before proceeding. Stale processes cause the next run to hang or produce incorrect results silently.

- **Wait for full completion**: always use `bash cosim.sh ... 2>&1 | tee <logfile>` and wait for the script to exit completely before inspecting results. Do not interrupt, background, or `Ctrl-C` mid-run — doing so may leave orphan processes.

- **Log preservation**: use `tee` to save each run's output to a distinct log file. Name logs after the change being tested (e.g. `build/cosim-phaseN-microbench.log`) so they can be compared across runs.

#### Cleanup

```bash
make -C difftest fpga-clean vcs-clean
```

---

### 2.4 Palladium (PLDM)

Generate the RTL first, then create the release package:

```bash
make -C difftest fpga-release
```

The release contains the CPU top-level `Makefile` at its root and the DiffTest
makefiles and Palladium scripts under `difftest/`. In a new shell:

```bash
source ~/workspace/pldm-env.sh
cd difftest
```

**Build**

```bash
make pldm-build NUM_CORES=1 SYNTHESIS=0 DIFFTEST_PERFCNT=1 \
  WITH_CHISELDB=0 WITH_CONSTANTIN=0 DISABLE_DIFFTEST_RAM_DPIC=1
```

Build parameters:

| Parameter | Meaning |
|-----------|---------|
| `NUM_CORES=N` | Must match the generated design |
| `DIFFTEST_PERFCNT=1` | Enable DPI/performance-counter statistics |
| `DISABLE_DIFFTEST_RAM_DPIC=1` | Use the RTL RAM path instead of RAM DPI calls |
| `NO_DIFF=1` | Remove DiffTest transport at hardware compile time |
| `SYNTHESIS=1` | Use the synthesis clock entry and omit testbench DPI |
| `WITH_CHISELDB=0` / `WITH_CONSTANTIN=0` | Disable optional ChiselDB/ConstantIn paths |

For non-synthesis builds, `pldm-build` first resolves `pldm-lib`, then runs
`vlan` and `ixcom`. Clean `pldm-compile` before switching hardware modes.

**Run**

```bash
make pldm-run SYNTHESIS=0 \
  PLDM_EXTRA_ARGS="+workload=$WORKLOAD +ram_size=8GB +diff=$REF_SO"
```

Run parameters:

| Parameter | Meaning |
|-----------|---------|
| `+workload=FILE` | Linux image |
| `+ram_size=SIZE` | Simulated memory size, for example `8GB` |
| `+diff=FILE` | Enable REF checking |
| `+no-diff` | Disable checking but keep hardware transport |
| `+max-cycles=N` | Bounded cycle window; report it as a window, not completed workload |

The four modes are selected as follows:

```bash
# full checking: build with NO_DIFF=0, run with +diff
make pldm-run SYNTHESIS=0 \
  PLDM_EXTRA_ARGS="+workload=$WORKLOAD +ram_size=8GB +diff=$REF_SO"
# transport only: build with NO_DIFF=0, run with +no-diff
make pldm-run SYNTHESIS=0 \
  PLDM_EXTRA_ARGS="+workload=$WORKLOAD +ram_size=8GB +no-diff"
# no transport: build with NO_DIFF=1, run with +no-diff
make pldm-run NO_DIFF=1 SYNTHESIS=0 \
  PLDM_EXTRA_ARGS="+workload=$WORKLOAD +ram_size=8GB +no-diff"
# synthesis: build with SYNTHESIS=1, run with +no-diff
make pldm-run SYNTHESIS=1 \
  PLDM_EXTRA_ARGS="+workload=$WORKLOAD +ram_size=8GB +no-diff"
```

**Debug and waveforms**

`pldm-debug` uses the same runtime arguments as `pldm-run`, but adds FSDB
waveform probing through `scripts/palladium/run_debug.tcl`:

```bash
make pldm-debug SYNTHESIS=0 \
  PLDM_EXTRA_ARGS="+workload=$WORKLOAD +ram_size=8GB +diff=$REF_SO"
```

It writes `debug-*.log` and `pldm_db` under `build/pldm-compile`. The normal
`pldm-run` path does not create a waveform database. `traceMemSize` in
`run_debug.tcl` is measured in ns, so at a 50 MHz clock (20 ns per cycle):

```text
traceMemSize(ns) = cycles * 20
cycles = traceMemSize(ns) / 20
```

For example, `traceMemSize 2000000` records 2 ms, or 100,000 cycles (0.1M
cycles). A larger value increases waveform storage; it does not change the
workload or the DUT clock.

When only C++ or headers change and the hardware interface is unchanged, force
the original whole-library build without running `vlan` or `ixcom`:

```bash
make -B pldm-lib NUM_CORES=1 SYNTHESIS=0 DIFFTEST_PERFCNT=1 \
  WITH_CHISELDB=0 WITH_CONSTANTIN=0
```

Replacing only the REF SO does not require a rebuild; pass the new path with
`+diff` on the next run. The final `build/pldm-compile/run-*.log` contains
`eval/sec`; divide it by two for cycles/s with this testbench clock. This is
separate from the software PerfCnt KHz/KIPS report.

## 3. Debugging Artifacts

### 3.1 Console Output (Mismatch Log)

The console output is the **first place** to look when a mismatch occurs. When difftest detects a discrepancy, it prints:

- The **failing checker name** (e.g. `InstrCommit`, `CSRState`)
- The **DUT state** and **REF state** at the point of mismatch
- The **cycle number** of the failure

**How to use:**

1. Note which checker failed from the console output.
2. Locate the checker source in [`src/test/csrc/difftest/checkers/`](../src/test/csrc/difftest/checkers) and read its comparison logic.
3. Inspect the printed DUT vs. REF state to understand which fields diverged.

**Commands by environment:**

| Environment | Command |
|-------------|---------|
| EMU | `./build/emu -i $WORKLOAD --diff $REF_SO` |
| simv | `./build/simv +workload=$WORKLOAD +diff=$REF_SO` |
| FPGA Sim | `bash difftest/scripts/fpga_sim/cosim.sh WORKLOAD=$WORKLOAD DIFF=$REF_SO` |

No special build flags are needed — any build with difftest enabled will produce mismatch logs.

### 3.2 Query DB

Query DB records per-event DiffTest state into a **SQLite database** at `build/difftest_query.db`. It captures every bundle event across the transport pipeline, allowing post-mortem inspection.

**When to use:**

- When a mismatch might be caused by transport reordering, dropped events, or stage-specific transformations (squash/batch/delta).
- Compare DBs from runs with different `--difftest-config` settings to determine which transport stage correlates with the mismatch.
- Compare DBs from different code revisions to find regressions.

**How to use:**

1. Build with `DIFFTEST_QUERY=1`, then run normally. The DB file `build/difftest_query.db` is produced automatically.
2. Open with any SQLite client (e.g. `sqlite3`, DB Browser for SQLite).
3. Each DiffTest bundle type has its own table; query by cycle or event fields.
4. Use the hex conversion script for easier inspection:

```bash
python3 difftest/scripts/query/convert_hex.py build/difftest_query.db
# Produces: build/difftest_query_hex.db
```

Relevant code: [`src/test/csrc/common/query.cpp`](../src/test/csrc/common/query.cpp)

**Build & run by environment:**

| Environment | Build | Run |
|-------------|-------|-----|
| EMU | `make clean && make emu DIFFTEST_QUERY=1 -j2` | `./build/emu -i $WORKLOAD --diff $REF_SO` |
| simv | `make clean && make simv DIFFTEST_QUERY=1 VCS=verilator -j2` | `./build/simv +workload=$WORKLOAD +diff=$REF_SO` |
| FPGA Sim | Add `DIFFTEST_QUERY=1` to Step 2 (fpga-build) in §2.3 | `bash difftest/scripts/fpga_sim/cosim.sh WORKLOAD=$WORKLOAD DIFF=$REF_SO` |

#### Reference DB Comparison

When debugging transport-stage issues (squash/batch/delta), comparing a suspect Query DB against a known-good **reference DB** is the most effective approach.

**Creating a reference DB:**

Run the same workload with difftest on a known-good code revision (or with a simpler `--difftest-config` that bypasses the suspect stage). Save the resulting `build/difftest_query.db` as your reference:

```bash
cp build/difftest_query.db ref-microbench.db   # or ref-linux.db
```

**Hex conversion (required before comparison):**

Query DB stores values in raw format. Convert both the suspect DB and the reference DB to hex for readable comparison:

```bash
python3 difftest/scripts/query/convert_hex.py build/difftest_query.db
# Produces: build/difftest_query_hex.db

python3 difftest/scripts/query/convert_hex.py ref-microbench.db
# Produces: ref-microbench-hex.db
```

**Cross-DB comparison with ATTACH:**

Use SQLite's `ATTACH` to join tables across the suspect and reference DBs in a single query:

```bash
sqlite3 build/difftest_query_hex.db \
  "ATTACH 'ref-microbench-hex.db' AS ref;
   SELECT a.STEP, a.NFUSED AS dut, b.NFUSED AS ref
   FROM main.InstrCommit a
   JOIN ref.InstrCommit b ON a.STEP=b.STEP AND a.MY_INDEX=b.MY_INDEX
   WHERE a.NFUSED != b.NFUSED
   ORDER BY a.STEP LIMIT 20;"
```

Replace the table name (`InstrCommit`) and column (`NFUSED`) with the checker and field that diverged. The first divergent STEP typically points to the root cause.

### 3.3 Waveforms

Waveforms capture hardware signal transitions and are used to inspect timing and event ordering at the RTL level. Build with waveform support enabled, then dump at runtime.

**When to use:**

- After formulating a hypothesis from mismatch logs or Query DB, verify timing and signal behavior.
- Check whether the expected DiffTest probe fired.
- Check whether squash, batch, or delta changed event timing relative to probes.
- Check whether the DUT stopped producing valid events.

**How to use:**

Open the generated `.vcd` or `.fst` file with a waveform viewer (e.g. GTKWave). Navigate to the suspect cycle range and inspect DiffTest probe signals and DUT outputs.

**Build & run by environment:**

| Environment | Build | Run |
|-------------|-------|-----|
| EMU (VCD) | `make clean && make emu EMU_TRACE=1 -j2` | `./build/emu -i $WORKLOAD --dump-wave -b 10 -e 12 --diff $REF_SO` |
| EMU (full) | Same as above | `./build/emu -i $WORKLOAD --dump-wave-full -e 12 --diff $REF_SO` |
| simv (FST) | `make clean && make simv VCS=verilator EMU_TRACE=fst -j2` | `./build/simv +workload=$WORKLOAD +diff=$REF_SO +dump-wave` |
| FPGA Sim | Add `EMU_TRACE=fst` to Step 3 (simv) in §2.3 | `bash difftest/scripts/fpga_sim/cosim.sh WORKLOAD=$WORKLOAD DIFF=$REF_SO WAVE=1` |

EMU runtime waveform options:

| Option | Effect |
|--------|--------|
| `--dump-wave` | Dump from `-b` (log-begin) to `-e` (log-end) cycle |
| `--dump-wave-full` | Dump from cycle 0 to `-e` cycle |
| `--wave-path=FILE` | Custom output path (default: `build/emu.vcd` or `build/emu.fst`) |
| `-b NUM` | Start cycle for waveform dump |
| `-e NUM` | End cycle for waveform dump |

---

## 4. Debug Workflow

1. **Reproduce** the mismatch with `--diff` (or `+diff`) and capture the console output. Note the failing checker name and cycle.
2. **Locate** the checker source in [`src/test/csrc/difftest/checkers/`](../src/test/csrc/difftest/checkers). Read its comparison logic and understand which fields diverged from the printed DUT/REF state.
3. **Query DB** (if transport stages are suspected): rebuild with `DIFFTEST_QUERY=1`, collect `build/difftest_query.db` from at least two runs (e.g. different `--difftest-config` settings or code revisions). Compare the DBs to narrow which transport stage is implicated.
4. **Waveform** (for RTL-level verification): after forming a hypothesis, rebuild with `EMU_TRACE=1` (or `EMU_TRACE=fst` for simv). Dump focused waveforms for the suspect time range to validate timing and signal ordering.

---

## 5. Phased Verification Strategy

When making multi-step changes to the hardware transport pipeline (e.g. modifying Squash, Batch, and Delta together), use a phased approach to isolate regressions early.

### Principles

- **One logical change per phase.** Each phase should modify one module or one aspect of the pipeline. Do not combine unrelated changes in the same phase.
- **Gate on tests before proceeding.** A phase is complete only when all required tests pass. Never start the next phase on a failing baseline.
- **Use a progress log.** Record each phase's changes, test results, and any debugging notes in a progress log. This provides a clear audit trail and makes it easier to bisect regressions.

### Test Ladder

Run tests in order of increasing cost. Stop at the first failure.

| Step | Test | Pass Criteria | Approx. Time |
|------|------|---------------|---------------|
| 1 | microbench | `HIT GOOD TRAP`, no `ABORT`/`mismatch` | ~1–2 min |
| 2 | linux (short) | No `ABORT`/`mismatch` within a `timeout 300` window | 5 min |
| 3 | linux (long) | No `ABORT`/`mismatch` within a `timeout 600` window | 10 min |

- Step 1 catches most functional regressions quickly.
- Step 2 exercises more complex boot code paths and interrupt handling.
- Step 3 is a final confidence check for timing-sensitive or rare-event issues. Only run after all phases pass Steps 1–2.

### Typical Workflow

1. **Compile** (full three-step build for FPGA Sim, or `make emu` for EMU).
2. **Run microbench.** If it fails, debug and fix before running linux.
3. **Run linux (5 min).** If it fails, the issue is likely related to more complex instruction sequences or interrupt timing.
4. After **all phases pass** Steps 1–2, run the **final 10-min linux test** once as the acceptance gate.
5. Record results in the progress log after each step.
