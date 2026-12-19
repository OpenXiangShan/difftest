# Remote XDMA relay

When the FPGA board host CPU cannot keep up with high-frequency FastREF/ForkREF
checking, the optional relay offloads `fpga-host`, packet parsing and REF
workers to a stronger compute machine over TCP while keeping XDMA device I/O on
the board machine. It uses the same packet pool and fork REF implementation as
local XDMA; no NEMU or XDMA driver changes are required. Leave `XDMA_RELAY_*`
variables unset for local I/O.

## Layout

This plugin owns the relay client, wire protocol, board daemon, build rules
and documentation. The FPGA Makefile includes `relay.mk` to link the client;
the existing XDMA transport keeps only I/O dispatch and packet assembly hooks.
Local XDMA remains the default unless the relay environment is configured.

## Build and start

Build `fpga-host` normally on the compute machine. Build the board executable
on the board machine with `make fpga-xdma-relay`. Create a private, per-run
token file on each machine with the same random value (32 to 128 bytes;
trailing newlines are ignored). Keep the files readable only by the run owner.
Do not put the token in arguments or logs.

On the compute machine, export these before starting `fpga-host`:

    export XDMA_RELAY_LISTEN=192.0.2.10
    export XDMA_RELAY_PORT=55273
    export XDMA_RELAY_TOKEN_FILE=/private/run/relay.token
    export XDMA_RELAY_COMPRESSED_POOL=1
    ./build/fpga-host <normal FPGA host arguments>

On the board machine:

    ./build/fpga-xdma-relay --connect 192.0.2.10 --port 55273 \
      --token-file /private/run/relay.token

### UVHS GBus relay (`fpga-gbus-relay`)

On UVHS systems using GeneralBus (`DIFFTEST_HOSTIF=GBUS`), the runtime host
typically has slower single-core CPU performance than a dedicated compute host,
and `libuvgbus.so`'s built-in remote TCP RPC adds heavy per-call latency over
the network. `fpga-gbus-relay` bridges local `libuvgbus.so` (`127.0.0.1`) on
the UVHS runtime machine to the same MASK-COL + ZSTD relay protocol:

- **Compute host**: runs standard `fpga-host` (built with default
  `DIFFTEST_HOSTIF=XDMA` and `USE_XDMA_H2C=1` for H2C workload loading;
  **zero `libuvgbus.so` dependency**).
- **UVHS runtime host**: runs `fpga-gbus-relay` (the only binary that links
  vendor `libuvgbus.so`, talking locally to `uv_runtime_daemon` over loopback).

Build `fpga-gbus-relay` with the vendor runtime SDK path:

    make fpga-gbus-relay GBUS_RUNTIME_ROOT=/path/to/uvhs/gbus_runtime

Start it on the UVHS runtime machine (or launch everything from the compute
host with `env-scripts` `make -s relay_host_env DIFFTEST_HOSTIF=GBUS ...`):

    ./build/fpga-gbus-relay --connect 192.0.2.10 --port 55273 \
      --token-file /private/run/relay.token --gbus-host 127.0.0.1 --board 0 --fpga 2

With `env-scripts`, `make -s relay_host_env ...` automates launching the board
daemon (`fpga-xdma-relay` for XDMA, `fpga-gbus-relay` for GBus) over SSH,
provisioning the token file, and exporting `XDMA_RELAY_*` and
`FPGA_HOST_CLEANUP_CMD` so all commands are launched from the compute host.

The compute machine listens and the board connects. Either command may start
first: the listener and daemon each allow 120 seconds to establish the session.
`--connect-timeout SECONDS` changes the daemon's initial connection deadline.
An explicit IPv4 bind address is required. The daemon defaults to `/dev/xdma0`;
`--device-prefix PATH` selects the device family. It runs in the foreground,
serves one session and exits on disconnection or SIGINT/SIGTERM. It never
silently reconnects a broken session. `env-scripts` can own SSH launch, token
files and cleanup; this executable itself does not manage SSH or UART.

## Compression and transport semantics

A token handshake authenticates the control connection and each C2H channel.
The compute host sends its generated channel count and packet layout macros
(`DMA_PACKGE_NUM`, `CONFIG_DIFFTEST_BATCH_BYTELEN`, `sizeof(DmaDiffPackge)`)
during the control handshake, so the board daemon remains independent of any
specific CPU profile.

C2H reads start only when the host requests the stream, after workload
initialization. Compression is enabled by default using a 3-stage streaming
pipeline (reader -> MASK-COL + ZSTD compressor -> TCP sender; default ZSTD
level 5 for `fpga-xdma-relay`, level 1 for `fpga-gbus-relay`) with bounded
queues (32 MiB raw / 16 MiB wire) and 15 ms idle slab flushes:

- For 32-byte-aligned batch payloads, `FRAME_MASK32` strips zero bytes per
  32-byte chunk, transposes hot byte lanes with adaptive 1-byte deltas, and
  compresses each self-contained slab with ZSTD.
- Non-canonical or unaligned chunks fall back automatically to `FRAME_RAW`
  (ZSTD-compressed, or raw if incompressible).
- Pass `--raw` to disable MASK-COL columnar coding (plain ZSTD), or
  `--no-zstd` to send uncompressed `FRAME_RAW` frames (required when
  `fpga-host` is built with `NO_ZSTD_COMPRESSION`).
- Set `XDMA_RELAY_COMPRESSED_POOL=1` on the compute host to store compressed
  slabs directly in the shared fork ring (`XDMA_RELAY_POOL_MB` overrides ring
  size, default auto-sized >= 16 MiB).

Short reads preserve byte order; the host accumulator publishes only complete
packets. Driver errors, including `ETIMEDOUT`, are forwarded as errors instead
of being converted to successful reads. Whether a timeout can be retried during
fork checker drain remains the host's policy. EOF and broken/truncated frames
cannot complete a packet successfully. Socket I/O has a 300-second inactivity
timeout; host shutdown also shuts down its sockets to wake receiver threads
immediately.

Control RPCs perform exactly one requested 32-bit MMIO read/write, avoiding
adjacent registers with possible side effects. H2C writes use aligned buffers
and bounded 4 MiB requests. Bypass access is unsupported. Frame lengths and
profile sizes are bounded; invalid handshakes or authentication fail closed.
Forked checkers inherit descriptors but only the supervisor owns socket
shutdown; REF children continue reading the shared packet pool, not TCP
streams.

Use a trusted, isolated network or an external encrypted tunnel. Tokens provide
session authentication, not encryption. The board machine must retain exclusive
ownership of XDMA devices, reset controls and UART for the run.
