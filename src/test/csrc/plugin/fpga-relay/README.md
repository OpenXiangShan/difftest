# Remote FPGA Relay (XDMA & UVHS GBus)

When the FPGA board host or UVHS runtime machine cannot keep up with
high-frequency FastREF/ForkREF checking, the relay offloads `fpga-host`, packet
decoding, and REF workers to a stronger compute machine over TCP while keeping
physical board I/O local to the board/runtime machine. Leave `FPGA_RELAY_*`
unset to access local `/dev/xdma0_*` devices directly.

The framed MASK-COL + ZSTD protocol removes legacy V1 framing: **upgrade
`fpga-host` and the board daemon (`fpga-xdma-relay` / `fpga-gbus-relay`)
together.** Both sides link `libzstd`.

## Layout

```text
src/test/csrc/plugin/fpga-relay/
├── wire.h                       # Shared framed wire protocol & MASK-COL + ZSTD codec
├── relay.mk                     # Injects host/fpga_relay.cpp into fpga-host; builds daemons
├── README.md                    # This document
├── host/                        # Compiled into fpga-host (zero libuvgbus.so dependency)
│   ├── fpga_relay.h             # FpgaRelayClient & FpgaRelaySlabDecoder
│   └── fpga_relay.cpp
└── runtime/                     # Standalone board/runtime daemons
    ├── daemon.h                 # Common CLI, WireQueue, SlabEncoder/Accumulator, RPC, TCP sender
    ├── xdma_daemon.cpp          # Local /dev/xdma0_* daemon -> build/fpga-xdma-relay
    ├── gbus_daemon.cpp          # UVHS GBus daemon -> build/fpga-gbus-relay
    ├── z16_decode.h             # GBS2 Z16 dual-slot frame validator & decoder
    └── uvaps_gbus_runtime.h     # Vendor libuvgbus.so C++ API header
```

`relay.mk` explicitly adds only `host/fpga_relay.cpp` to `FPGA_CXXFILES` (this
directory is not globbed by host or simulation Makefiles).

## Build and start

Create a private, per-run token file on both machines with the same random value
(32 to 128 bytes; trailing newlines ignored), readable only by the run owner. Do
not pass the token in arguments or logs.

### Compute host (`fpga-host`)

Build `fpga-host` normally — a single uniform binary with **zero `libuvgbus.so`
dependency** talks to local XDMA, `fpga-xdma-relay`, and `fpga-gbus-relay`:

```sh
export FPGA_RELAY_LISTEN=192.0.2.10
export FPGA_RELAY_PORT=55273
export FPGA_RELAY_TOKEN_FILE=/private/run/relay.token
./build/fpga-host <normal FPGA host arguments>
```

### Board host for XDMA (`fpga-xdma-relay`)

```sh
make fpga-xdma-relay
./build/fpga-xdma-relay --connect 192.0.2.10 --port 55273 \
  --token-file /private/run/relay.token
```

### UVHS runtime host for GBus (`fpga-gbus-relay`)

`fpga-gbus-relay` is the **only** binary that links vendor `libuvgbus.so`
(talking to local `uv_runtime_daemon` over `127.0.0.1`), supporting **1 channel**
with the fixed GBS2 native layout (**8×64 B batch, 96 B entry**). For single-host
runs on the runtime machine itself, point both sides at `127.0.0.1`.

```sh
make fpga-gbus-relay GBUS_RUNTIME_ROOT=/path/to/uvhs/gbus_runtime
./build/fpga-gbus-relay --connect 192.0.2.10 --port 55273 \
  --token-file /private/run/relay.token --gbus-host 127.0.0.1 --board 0 --fpga 2
```

With `env-scripts`, `make -s relay_host_env ...` automates SSH daemon launch
(selecting `fpga-xdma-relay` or `fpga-gbus-relay` from `DIFFTEST_HOSTIF`), token
provisioning, `FPGA_RELAY_*` exports, and cleanup.

## Options and environment variables

### Host environment variables (`fpga-host`)

| Variable | Default | Description |
| --- | --- | --- |
| `FPGA_RELAY_LISTEN` | *(unset)* | Explicit IPv4 bind address; setting this enables relay mode |
| `FPGA_RELAY_PORT` | *(required)* | TCP listening port (`1..65535`) |
| `FPGA_RELAY_TOKEN_FILE` | *(required)* | Path to shared 32–128 B authentication token file |
| `FPGA_RELAY_COMPRESSED_POOL` | `1` (enabled) | Store received wire slabs directly in the shared fork ring for on-demand per-process decoding (single-channel mode). Set `0`/`false`/`off` to disable |
| `FPGA_RELAY_POOL_MB` | auto (`[16, 256]` MiB) | Override compressed slab ring size in MiB (`16..4096`, rounded up to a power of two; invalid values fail fast) |

### Daemon CLI options

Common to both `fpga-xdma-relay` and `fpga-gbus-relay`:

- `--connect IPv4` (required): compute host IPv4 address.
- `--port N` (required): compute host TCP port (`1..65535`).
- `--token-file PATH` (required): shared token file path.
- `--connect-timeout SECONDS` (default `120`): initial connection deadline.
- `--level N` (`1..19`, default `5` for XDMA, `1` for GBus): ZSTD compression level.
- `--slab-pkts N` (default `4096` for XDMA, `1920` = 2 slots for GBus): target packets per compressed slab (capped by `MAX_BLOCK / packet_bytes`).

XDMA-specific (`fpga-xdma-relay`):

- `--device-prefix PATH` (default `/dev/xdma0`): XDMA char device prefix (`_user`, `_c2h_N`, `_h2c_0`).
- `--batch-read N` (default `64`): packets requested per C2H `read()` after the initial single-packet sizing read.

GBus-specific (`fpga-gbus-relay`):

- `--gbus-host HOST` (default `127.0.0.1`): local UVHS runtime daemon hostname/IP.
- `--board N` (`0..255`, default `0`): UVHS board index.
- `--fpga N` (`0..3`, default `2`): target FPGA hosting `U_GBUS_HOST`.
- `TMPDIR` (environment variable): preferred directory for temporary per-slot DMA files (falls back to `/dev/shm`, then `/tmp`).

Both daemons run in the foreground, serve one session, and exit on disconnect or
`SIGINT`/`SIGTERM` without silent reconnect.

## Compression and transport semantics

The compute host sends its channel count and layout macros (`DMA_PACKGE_NUM`,
`CONFIG_DIFFTEST_BATCH_BYTELEN`, `sizeof(DmaDiffPackge)`) during the control
handshake so daemons remain independent of any specific CPU profile.

C2H reads start only when the host requests the stream. Both daemons run a
3-stage pipeline (reader -> MASK-COL + ZSTD slab encoder -> TCP sender) with
15 ms idle flushes, a 16 MiB wire queue on both daemons, a 32 MiB raw queue on
`fpga-xdma-relay`, and a 64-slot queue on `fpga-gbus-relay`:

- For 32-byte-aligned canonical batch payloads, `FRAME_MASK32` strips zero bytes
  per 32-byte chunk, transposes hot byte lanes with adaptive 1-byte deltas, and
  compresses each self-contained slab with ZSTD.
- Non-canonical, unaligned, or incompressible chunks automatically fall back to
  ZSTD-compressed or uncompressed `FRAME_RAW`.

Short reads preserve byte order; XDMA idle/timeout flushes emit only whole
packets and deliver `FRAME_EOF(ETIMEDOUT)` so `fpga-host` keeps ForkREF draining
alive. `fpga-gbus-relay` validates Z16 frame headers before issuing hardware
`CONSUME`, handles `STOP_STREAM` on the control channel to stop C2H and return
final hardware verification status before `HOST_IO_LINK_ENABLE=0`, and supports
`H2C` workload writes and 32-bit BAR reads/writes over the control channel. The transport is unencrypted and intended
for a trusted internal network or tunnel; the shared token prevents accidental
cross-session attachment.
