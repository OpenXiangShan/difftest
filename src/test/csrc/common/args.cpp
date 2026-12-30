/***************************************************************************************
* Copyright (c) 2025-2026 Beijing Institute of Open Source Chip (BOSC)
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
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

#include "args.h"
#include "ram.h"
#include "remote_bitbang.h"
#include "splitview.h"
#if defined(FPGA_HOST) && defined(FPGA_SIM)
#include "xdma_sim.h"
#endif
#if defined(CONFIG_DIFFTEST_AMUCTRLEVENT) && !defined(CONFIG_NO_DIFFTEST) && !defined(CONFIG_DIFFTEST_MMA_CUDA)
#include "mma/backend/client/mma_backend_connection.h"
#endif
#ifndef CONFIG_NO_DIFFTEST
#include "reftrace/refdrive_trace.h"
#endif
#include <cerrno>
#include <cmath>
#include <getopt.h>
#include <stdexcept>
#ifdef CONFIG_DIFFTEST_IOTRACE
#include "difftest-iotrace.h"
#endif // CONFIG_DIFFTEST_IOTRACE

enum {
  OPT_SPLITVIEW_LOG = 1000,
  OPT_DB_PATH,
  OPT_NO_SQUASH,
  OPT_SQUASH_SIZE,
  OPT_NO_SQUASH_AFTER_INSTR,
  OPT_CPU_AXI_DELAY,
#ifndef CONFIG_NO_DIFFTEST
  OPT_STUCK_CHECK,
#endif
  OPT_MMA_CPU_THREADS,
#ifdef FPGA_HOST
  OPT_NO_LINK,
  OPT_XDMA_BATCH_READ,
#ifdef FPGA_SIM
  OPT_XDMA_SIM_ID,
#endif
  OPT_ILA_SIZE,
  OPT_TAKE_CPT,
#endif
  OPT_CORE_CLOCK_HALF_PERIOD,
  OPT_ACCELERATOR_CLOCK_HALF_PERIOD,
#ifdef CONFIG_DIFFTEST_FAST_REF
  OPT_REF_MODE,
#endif
#ifdef CONFIG_DIFFTEST_FORK_REF
  OPT_REF_FORK_INTERVAL,
  OPT_PACKET_POOL_LOG2,
#endif
  OPT_DUMP_REFDRIVE_TRACE,
  OPT_LOAD_REFDRIVE_TRACE,
};

static inline long long int atoll_strict(const char *str, const char *arg) {
  if (strspn(str, " +-0123456789") != strlen(str)) {
    printf("[ERROR] --%s=NUM only accept numeric argument\n", arg);
    exit(EINVAL);
  }
  return atoll(str);
}

static uint64_t parse_instr_count(const char *str, const char *arg) {
  char *end = nullptr;
  long double count = std::strtold(str, &end);
  if (end == str) {
    fprintf(stderr, "[ERROR] --%s requires a number followed by an optional K/M/B suffix\n", arg);
    exit(EINVAL);
  }

  long double scale = 1.0L;
  switch (*end) {
    case '\0': break;
    case 'K':
      scale = 1.0e3L;
      end++;
      break;
    case 'M':
      scale = 1.0e6L;
      end++;
      break;
    case 'B':
      scale = 1.0e9L;
      end++;
      break;
    default:
      fprintf(stderr, "[ERROR] --%s requires a number followed by an optional K/M/B suffix\n", arg);
      exit(EINVAL);
  }

  long double scaled = count * scale;
  long double rounded = std::round(scaled);
  if (*end != '\0' || !std::isfinite(rounded) || scaled < 0 || rounded > static_cast<long double>(UINT64_MAX)) {
    fprintf(stderr, "[ERROR] --%s is outside the uint64 range\n", arg);
    exit(EINVAL);
  }
  return static_cast<uint64_t>(rounded);
}

static inline void print_help(const char *file) {
  printf("Usage: %s [OPTION...]\n", file);
  printf("\n");
#ifdef CONFIG_DIFFTEST_FAST_REF
#ifdef CONFIG_DIFFTEST_FORK_REF
  printf("      --ref-mode=MODE        slow, fast, or fork (default: fork)\n");
#else
  printf("      --ref-mode=MODE        slow or fast (default: slow)\n");
#endif
#endif
#ifdef CONFIG_DIFFTEST_FORK_REF
  printf("      --ref-fork-interval=N  REF segment interval in seconds, default: 1\n");
  printf("      --packet-pool-log2=N  log2 of fork packet slots (default: 22)\n");
#endif
  printf("  -s, --seed=NUM             use this seed\n");
  printf("  -C, --max-cycles=NUM       execute at most NUM cycles\n");
#ifndef CONFIG_NO_DIFFTEST
  printf("      --stuck-check=NUM      check instruction progress every N cycles (default: -1 for disabled)\n");
#endif
  printf("  -I, --max-instr=NUM        execute at most NUM instructions\n");
  printf("  -W, --warmup-instr=NUM     the number of warmup instructions\n");
  printf("  -D, --stat-cycles=NUM      the interval cycles of dumping statistics\n");
  printf("  -i, --image=FILE           run with this image file\n");
  printf("  -r, --gcpt-restore=FILE    overwrite gcptrestore img with this image file\n");
  printf("  -b, --log-begin=NUM        display log from NUM th cycle\n");
  printf("  -e, --log-end=NUM          stop display log at NUM th cycle\n");
#ifdef DEBUG_REFILL
  printf("  -T, --track-instr=ADDR     track refill action concerning ADDR\n");
#endif
#ifdef ENABLE_IPC
  printf("  -R, --ipc-interval=NUM     the interval insts of drawing IPC curve\n");
#endif
  printf("  -X, --fork-interval=NUM    LightSSS snapshot interval (in seconds), default: 10\n");
  printf("      --overwrite-nbytes=N   set valid bytes, but less than 0xf00, default: 0xe00\n");
  printf("      --overwrite-auto       overwrite size is automatically set of the new gcpt\n");
#ifdef PLUGIN_SIMFRONTEND
  printf("      --instr-trace          Setting the trace of instructions for SimFrontEnd\n");
#endif // PLUGIN_SIMFRONTEND
  printf("      --force-dump-result    force dump performance counter result in the end\n");
  printf("      --load-snapshot=PATH   load snapshot from PATH\n");
  printf("      --enable-snapshot      enable simulation snapshots\n");
  printf("      --dump-wave            dump waveform when log is enabled\n");
  printf("      --dump-wave-full       dump full waveform when log is enabled\n");
  printf("      --dump-ref-trace       dump REF trace when log is enabled\n");
  printf("      --dump-commit-trace    dump commit trace when log is enabled\n");
#ifdef ENABLE_CHISEL_DB
  printf("      --dump-db              enable database dump\n");
  printf("      --db-path=FILE         dump database to FILE\n");
  printf("      --dump-select-db       select database's table to dump\n");
#endif
  printf("  -F, --flash                the flash bin file for simulation\n");
  printf("      --sim-run-ahead        let a fork of simulator run ahead of commit for perf analysis\n");
  printf("      --wave-path=FILE       dump waveform to a specified PATH\n");
  printf("      --ram-size=SIZE        simulation memory size, for example 8GB / 128MB\n");
  printf("      --cst-file=FILE        load constantin from FILE, stdin, or default init values\n");
  printf("      --enable-fork          enable folking child processes to debug\n");
  printf("      --no-diff              skip REF checking; keep DUT data and trap detection\n");
#ifdef FPGA_HOST
  printf("      --no-link              disable DiffTest transport (implies --no-diff)\n");
  printf("      --xdma-batch-read      enable C2H batch reads for local single-channel XDMA with a packet pool\n");
#ifdef FPGA_SIM
  printf("      --xdma-sim-id=ID       shared memory ID matching simv +xdma_sim_id=ID\n");
#endif
  printf("      --take-cpt=SPEC        FORK checkpoints: [instr:|cycle:](N|-N[,-N]...) (default: instr, K/M/B)\n");
  printf("      --ila-size=N           maximum DUT cycles ahead of SLOW, 0 disables (default)\n");
#endif
  printf("      --no-squash            disable squash\n");
  printf("      --squash-size=NUM      set maximum fused instructions, default: 255\n");
  printf("      --no-squash-after-instr=NUM disable squash after NUM committed instructions\n");
  printf("      --cpu-axi-delay=NUM    delay FPGA CPU AXI requests by NUM cycles, default: 0\n");
  printf("      --mma-cpu-threads=N    CPU MMA worker limit across DUT cores, default: 1\n");
  printf("      --diff=PATH            set the path of REF for differential testing\n");
  printf("      --enable-jtag          enable remote bitbang server\n");
  printf("      --remote-jtag-port     specify remote bitbang port\n");
#ifdef WITH_DRAMSIM3
  printf("      --dramsim3-ini         specify the ini file for DRAMSim3\n");
  printf("      --dramsim3-outdir      specify the output dir for DRAMSim3\n");
#endif
#ifdef CONFIG_EMU_COVERAGE
  printf("      --dump-coverage        enable coverage dump\n");
#endif // CONFIG_EMU_COVERAGE
  printf("      --load-difftrace=NAME  load from trace NAME\n");
  printf("      --dump-difftrace=NAME  dump to trace NAME\n");
  printf("      --dump-refdrive-trace=DIR record REF driving commands\n");
  printf("      --load-refdrive-trace=DIR drive REF with ref-drive (no DUT)\n");
  printf("      --iotrace-name=NAME    load from/dump to iotrace NAME\n");
  printf("      --dump-footprints=NAME dump memory access footprints to NAME\n");
  printf("      --as-footprints        load the image as memory access footprints\n");
  printf("      --dump-linearized=NAME dump the linearized footprints to NAME\n");
  printf("      --copy-ram=OFFSET      duplicate the memory at OFFSET\n");
  printf("      --splitview-log=PATH   write splitview uart.log, host.log, and all.log under PATH\n");
  printf("      --random-mem           initialize memory from --seed\n");
  printf("      --core-clock-half-period=N        core half-period in scheduler ticks\n");
  printf("      --accelerator-clock-half-period=N accelerator half-period in scheduler ticks\n");
  printf("  -h, --help                 print program help info\n");
  printf("\n");
}

CommonArgs parse_args(int argc, const char *argv[]) {
  CommonArgs args;
  int long_index = 0;
#ifndef CONFIG_NO_DIFFTEST
  extern const char *difftest_ref_so;
#endif // CONFIG_NO_DIFFTEST

  /* clang-format off */
  const struct option long_options[] = {
    { "load-snapshot",     1, NULL,  0  },
    { "dump-wave",         0, NULL,  0  },
    { "enable-snapshot",   0, NULL,  0  },
    { "force-dump-result", 0, NULL,  0  },
    { "diff",              1, NULL,  0  },
    { "no-diff",           0, NULL,  0  },
    { "enable-fork",       0, NULL,  0  },
    { "enable-jtag",       0, NULL,  0  },
    { "wave-path",         1, NULL,  0  },
    { "ram-size",          1, NULL,  0  },
    { "sim-run-ahead",     0, NULL,  0  },
    { "dump-db",           0, NULL,  0  },
    { "dump-select-db",    1, NULL,  0  },
    { "dump-coverage",     0, NULL,  0  },
    { "dump-ref-trace",    0, NULL,  0  },
    { "dump-commit-trace", 0, NULL,  0  },
    { "load-difftrace",    1, NULL,  0  },
    { "dump-difftrace",    1, NULL,  0  },
    { "dump-footprints",   1, NULL,  0  },
    { "as-footprints",     0, NULL,  0  },
    { "dump-linearized",   1, NULL,  0  },
    { "dump-wave-full",    0, NULL,  0  },
    { "overwrite-nbytes",  1, NULL,  0  },
    { "remote-jtag-port",  1, NULL,  0  },
    { "iotrace-name",      1, NULL,  0  },
    { "dramsim3-ini",      1, NULL,  0  },
    { "dramsim3-outdir",   1, NULL,  0  },
    { "overwrite-auto",    1, NULL,  0  },
    { "instr-trace",       1, NULL,  0  },
    { "copy-ram",          1, NULL,  0  },
    { "cst-file",          1, NULL,  0  },
    { "random-mem",        0, NULL,  0  },
    { "core-clock-half-period",        1, NULL, OPT_CORE_CLOCK_HALF_PERIOD },
    { "accelerator-clock-half-period", 1, NULL, OPT_ACCELERATOR_CLOCK_HALF_PERIOD },
    { "splitview-log",     1, NULL, OPT_SPLITVIEW_LOG },
    { "db-path",           1, NULL, OPT_DB_PATH },
    { "no-squash",         0, NULL, OPT_NO_SQUASH },
    { "squash-size",       1, NULL, OPT_SQUASH_SIZE },
    { "no-squash-after-instr", 1, NULL, OPT_NO_SQUASH_AFTER_INSTR },
    { "cpu-axi-delay",     1, NULL, OPT_CPU_AXI_DELAY },
#ifndef CONFIG_NO_DIFFTEST
    { "stuck-check",       1, NULL, OPT_STUCK_CHECK },
#endif
    { "mma-cpu-threads",   1, NULL, OPT_MMA_CPU_THREADS },
#ifdef FPGA_HOST
    { "no-link",           0, NULL, OPT_NO_LINK },
    { "xdma-batch-read",   0, NULL, OPT_XDMA_BATCH_READ },
#ifdef FPGA_SIM
    { "xdma-sim-id",       1, NULL, OPT_XDMA_SIM_ID },
#endif
    { "ila-size",          1, NULL, OPT_ILA_SIZE },
    { "take-cpt",          1, NULL, OPT_TAKE_CPT },
#endif
#ifdef CONFIG_DIFFTEST_FAST_REF
    { "ref-mode",          1, NULL, OPT_REF_MODE },
#endif
#ifdef CONFIG_DIFFTEST_FORK_REF
    { "ref-fork-interval",  1, NULL, OPT_REF_FORK_INTERVAL },
    { "packet-pool-log2",  1, NULL, OPT_PACKET_POOL_LOG2 },
#endif
    { "seed",              1, NULL, 's' },
    { "max-cycles",        1, NULL, 'C' },
    { "fork-interval",     1, NULL, 'X' },
    { "max-instr",         1, NULL, 'I' },
#ifdef DEBUG_REFILL
    { "track-instr",       1, NULL, 'T' },
#endif
    { "ipc-interval",      1, NULL, 'R' },
    { "warmup-instr",      1, NULL, 'W' },
    { "stat-cycles",       1, NULL, 'D' },
    { "image",             1, NULL, 'i' },
    { "gcpt-restore",      1, NULL, 'r' },
    { "log-begin",         1, NULL, 'b' },
    { "log-end",           1, NULL, 'e' },
    { "flash",             1, NULL, 'F' },
    { "help",              0, NULL, 'h' },
    { "dump-refdrive-trace", 1, NULL, OPT_DUMP_REFDRIVE_TRACE },
    { "load-refdrive-trace", 1, NULL, OPT_LOAD_REFDRIVE_TRACE },
    { 0,                   0, NULL,  0  }
  };
  /* clang-format on */

  int o;
  while ((o = getopt_long(argc, const_cast<char *const *>(argv), "-s:C:X:I:T:R:W:D:hi:r:m:b:e:F:", long_options,
                          &long_index)) != -1) {
    switch (o) {
      case OPT_DUMP_REFDRIVE_TRACE:
        if (args.refdrive_trace_name)
          throw std::runtime_error("Specify only one RefDriveTrace input/output option");
        args.refdrive_trace_name = optarg;
        args.refdrive_trace_is_read = false;
        break;
      case OPT_LOAD_REFDRIVE_TRACE:
        if (args.refdrive_trace_name)
          throw std::runtime_error("Specify only one RefDriveTrace input/output option");
        args.refdrive_trace_name = optarg;
        args.refdrive_trace_is_read = true;
        break;
      case 0:
        switch (long_index) {
          case 0: args.snapshot_path = optarg; continue;
          case 1: args.enable_waveform = true; continue;
          case 2: args.enable_snapshot = true; continue;
          case 3: args.force_dump_result = true; continue;
#ifndef CONFIG_NO_DIFFTEST
          case 4: difftest_ref_so = optarg; continue;
#endif // CONFIG_NO_DIFFTEST
          case 5: args.enable_diff = false; continue;
          case 6: args.enable_fork = true; continue;
          case 7: enable_simjtag = true; continue;
          case 8: args.wave_path = optarg; continue;
          case 9: args.ram_size = optarg; continue;
          case 10:
#ifdef ENABLE_RUNHEAD
            args.enable_runahead = true;
#else
            printf("[WARN] runahead is not enabled at compile time, ignore --sim-run-ahead\n");
#endif
            continue;
#ifdef ENABLE_CHISEL_DB
          case 11: args.dump_db = true; continue;
          case 12:
            args.dump_db = true;
            args.select_db = optarg;
            continue;
#else
          case 11:
          case 12: printf("[WARN] chisel db is not enabled at compile time, ignore --dump-db\n"); continue;
#endif
          case 13:
#ifdef CONFIG_EMU_COVERAGE
            args.dump_coverage = true;
#else
            printf("[WARN] coverage is not enabled at compile time, ignore --dump-coverage\n");
#endif // CONFIG_EMU_COVERAGE
            continue;
          case 14: args.enable_ref_trace = true; continue;
          case 15: args.enable_commit_trace = true; continue;
          case 16:
            args.trace_name = optarg;
            args.trace_is_read = true;
            continue;
          case 17:
            args.trace_name = optarg;
            args.trace_is_read = false;
            continue;
          case 18: args.footprints_name = optarg; continue;
          case 19: args.image_as_footprints = true; continue;
          case 20: args.linearized_name = optarg; continue;
          case 21:
            args.enable_waveform = true;
            args.enable_waveform_full = true;
            continue;
          case 22: args.overwrite_nbytes = atoll_strict(optarg, "overwrite_nbytes"); continue;
          case 23: remote_jtag_port = atoll_strict(optarg, "remote-jtag-port"); continue;
          case 24:
#ifdef CONFIG_DIFFTEST_IOTRACE
            extern void set_iotrace_name(char *s);
            set_iotrace_name(optarg);
#else
            printf("[WARN] iotrace is not enabled at compile time, ignore --iotrace-name");
#endif // CONFIG_DIFFTEST_IOTRACE
            continue;
          case 25:
#ifdef WITH_DRAMSIM3
            args.dramsim3_ini = optarg;
            continue;
#else
            printf("Dramsim3 is not enabled, but --dramsim3-ini is specified\n");
            exit(1);
            break;
#endif
          case 26:
#ifdef WITH_DRAMSIM3
            args.dramsim3_outdir = optarg;
            continue;
#else
            printf("Dramsim3 is not enabled, but --dramsim3-outdir is specified\n");
            exit(1);
            break;
#endif
          case 27: args.overwrite_nbytes_autoset = true; continue;
          case 28: args.instr_trace = optarg; continue;
          case 29: args.copy_ram_offset = parse_ramsize(optarg); continue;
          case 30: args.cst_file = optarg; continue;
          case 31: args.random_mem = true; continue;
        }
        // fall through
      default: print_help(argv[0]); exit(0);
      case OPT_SPLITVIEW_LOG:
        args.splitview_log_path = optarg;
        common_splitview_set_log_path(args.splitview_log_path);
        continue;
      case OPT_DB_PATH:
#ifdef ENABLE_CHISEL_DB
        args.db_path = optarg;
#else
        printf("[WARN] chisel db is not enabled at compile time, ignore --db-path\n");
#endif
        continue;
      case OPT_NO_SQUASH: args.enable_squash = false; continue;
      case OPT_SQUASH_SIZE: {
        long long squash_size = atoll_strict(optarg, "squash-size");
        if (squash_size < 0 || squash_size > UINT8_MAX) {
          fprintf(stderr, "[ERROR] --squash-size must be in range [0, 255]\n");
          exit(EINVAL);
        }
        args.squash_size = static_cast<uint8_t>(squash_size);
        continue;
      }
      case OPT_NO_SQUASH_AFTER_INSTR:
        args.no_squash_after_instr = parse_instr_count(optarg, "no-squash-after-instr");
        continue;
#ifdef CONFIG_DIFFTEST_FAST_REF
      case OPT_REF_MODE:
        if (!strcmp(optarg, "slow"))
          args.ref_mode = RefMode::SLOW;
        else if (!strcmp(optarg, "fast"))
          args.ref_mode = RefMode::FAST;
#ifdef CONFIG_DIFFTEST_FORK_REF
        else if (!strcmp(optarg, "fork"))
          args.ref_mode = RefMode::FORK;
#endif
        else {
          fprintf(stderr, "[ERROR] invalid --ref-mode '%s' for this build\n", optarg);
          exit(EINVAL);
        }
        continue;
#endif
#ifdef CONFIG_DIFFTEST_FORK_REF
      case OPT_REF_FORK_INTERVAL:
        args.ref_fork_interval = 1000ULL * atoll_strict(optarg, "ref-fork-interval");
        continue;
      case OPT_PACKET_POOL_LOG2: args.packet_pool_log2 = atoll_strict(optarg, "packet-pool-log2"); continue;
#endif
#ifdef FPGA_HOST
      case OPT_ILA_SIZE: {
        const uint64_t size = parse_instr_count(optarg, "ila-size");
        if (size > UINT32_MAX) {
          fprintf(stderr, "[ERROR] --ila-size exceeds the uint32 range\n");
          exit(EINVAL);
        }
        args.ila_size = static_cast<uint32_t>(size);
        continue;
      }
      case OPT_XDMA_BATCH_READ: args.xdma_batch_read = true; continue;
#ifdef FPGA_SIM
      case OPT_XDMA_SIM_ID: xdma_sim_set_id(optarg); continue;
#endif
      case OPT_NO_LINK:
        args.enable_link = false;
        args.enable_diff = false;
        continue;
      case OPT_TAKE_CPT: args.take_cpt = optarg; continue;
#endif
      case OPT_CPU_AXI_DELAY: {
        long long cpu_axi_delay = atoll_strict(optarg, "cpu-axi-delay");
        if (cpu_axi_delay < 0 || static_cast<unsigned long long>(cpu_axi_delay) > UINT32_MAX) {
          fprintf(stderr, "[ERROR] --cpu-axi-delay must be in range [0, %" PRIu32 "]\n", UINT32_MAX);
          exit(EINVAL);
        }
        args.cpu_axi_delay = static_cast<uint32_t>(cpu_axi_delay);
        continue;
      }
#ifndef CONFIG_NO_DIFFTEST
      case OPT_STUCK_CHECK: {
        char *end = nullptr;
        errno = 0;
        auto interval = std::strtoll(optarg, &end, 10);
        if (errno == ERANGE || end == optarg || *end != '\0' || interval <= 0) {
          fprintf(stderr, "[ERROR] --stuck-check must be a positive int64 cycle interval\n");
          exit(EINVAL);
        }
        args.stuck_check = interval;
        continue;
      }
#endif
      case OPT_MMA_CPU_THREADS: {
        const long long count = atoll_strict(optarg, "mma-cpu-threads");
        if (count < 1 || static_cast<unsigned long long>(count) > UINT32_MAX) {
          fprintf(stderr, "[ERROR] --mma-cpu-threads must be in range [1, %" PRIu32 "]\n", UINT32_MAX);
          exit(EINVAL);
        }
        args.mma_cpu_threads = static_cast<uint32_t>(count);
        continue;
      }
      case OPT_CORE_CLOCK_HALF_PERIOD: {
        long long core_clock_half_period = atoll_strict(optarg, "core-clock-half-period");
        if (core_clock_half_period < 1 || static_cast<unsigned long long>(core_clock_half_period) > UINT32_MAX) {
          fprintf(stderr, "[ERROR] --core-clock-half-period must be in range [1, %" PRIu32 "]\n", UINT32_MAX);
          exit(EINVAL);
        }
        args.core_clock_half_period = static_cast<uint32_t>(core_clock_half_period);
        continue;
      }
      case OPT_ACCELERATOR_CLOCK_HALF_PERIOD: {
        long long accelerator_clock_half_period = atoll_strict(optarg, "accelerator-clock-half-period");
        if (accelerator_clock_half_period < 1 ||
            static_cast<unsigned long long>(accelerator_clock_half_period) > UINT32_MAX) {
          fprintf(stderr, "[ERROR] --accelerator-clock-half-period must be in range [1, %" PRIu32 "]\n", UINT32_MAX);
          exit(EINVAL);
        }
        args.accelerator_clock_half_period = static_cast<uint32_t>(accelerator_clock_half_period);
        continue;
      }
      case 's':
        if (std::string(optarg) != "NO_SEED") {
          args.seed = atoll_strict(optarg, "seed");
          Info("Using seed = %d\n", args.seed);
        }
        break;
      case 'C': args.max_cycles = atoll_strict(optarg, "max-cycles"); break;
      case 'X': args.fork_interval = 1000 * atoll_strict(optarg, "fork-interval"); break;
      case 'I': args.max_instr = atoll_strict(optarg, "max-instr"); break;
#ifdef DEBUG_REFILL
      case 'T':
        args.track_instr = std::strtoll(optarg, NULL, 0);
        Info("Tracking addr 0x%lx\n", args.track_instr);
        if (args.track_instr == 0) {
          printf("Invalid track addr\n");
          exit(1);
        }
        break;
#endif
      case 'R':
#ifdef ENABLE_IPC
        args.ipc_interval = atoll_strict(optarg, "ipc-interval");
        printf("Drawing IPC curve each %d cycles\n", args.ipc_interval);
        if (args.ipc_interval == 0) {
          printf("Invalid ipc interval\n");
          exit(1);
        }
#else
        printf("[WARN] drawing ipc curve is not enabled at compile time, ignore --ipc-interval\n");
#endif
        break;
      case 'W': args.warmup_instr = atoll_strict(optarg, "warmup-instr"); break;
      case 'D': args.stat_cycles = atoll_strict(optarg, "stat-cycles"); break;
      case 'i': args.image = optarg; break;
      case 'r': args.gcpt_restore = optarg; break;
      case 'b': args.log_begin = atoll_strict(optarg, "log-begin"); break;
      case 'e': args.log_end = atoll_strict(optarg, "log-end"); break;
      case 'F': args.flash_bin = optarg; break;
    }
  }

  args.enable_waveform = args.enable_waveform && !args.enable_fork;

#if defined(CONFIG_DIFFTEST_AMUCTRLEVENT) && !defined(CONFIG_NO_DIFFTEST) && !defined(CONFIG_DIFFTEST_MMA_CUDA)
#ifdef CONFIG_DIFFTEST_MMA_SYNC
  if (args.mma_cpu_threads != 1)
    printf("[WARN] --mma-cpu-threads has no effect with synchronous MMA verification\n");
#else
  MmaBackendConnection::set_thread_limit(args.mma_cpu_threads);
#endif
#else
  if (args.mma_cpu_threads != 1)
    printf("[WARN] --mma-cpu-threads requires the CPU MMA backend\n");
#endif

#ifdef FPGA_HOST
#if defined(FPGA_SIM) || !defined(USE_THREAD_MEMPOOL) || CONFIG_DMA_CHANNELS != 1
  if (args.xdma_batch_read) {
    fprintf(stderr, "[fpga-host] --xdma-batch-read requires local XDMA, DMA_CHANNELS=1 and USE_THREAD_MEMPOOL=1\n");
    exit(EXIT_FAILURE);
  }
#endif
#ifdef CONFIG_DIFFTEST_FORK_REF
  const bool can_capture = args.enable_diff && args.ref_mode == RefMode::FORK;
#else
  const bool can_capture = false;
#endif
  if (args.take_cpt && !can_capture) {
    fprintf(stderr, "[ERROR] FPGA checkpoints require REF checking with --ref-mode=fork\n");
    exit(EINVAL);
  }
  if (args.ila_size && (!args.enable_diff || !args.enable_link || args.refdrive_trace_name)) {
    fprintf(stderr, "[ERROR] --ila-size requires REF checking and cannot use RefDriveTrace\n");
    exit(EINVAL);
  }
#ifdef CONFIG_DIFFTEST_FAST_REF
  if (args.ila_size && args.ref_mode == RefMode::FAST) {
    fprintf(stderr, "[ERROR] --ila-size requires --ref-mode slow or fork\n");
    exit(EINVAL);
  }
#endif
#endif

#ifdef ENABLE_IPC
  char *ipc_image = (char *)malloc(255);
  char *ipc_file = (char *)malloc(255);
  strcpy(ipc_image, args.image);
  char *c = strchr(ipc_image, '/');
  while (c) {
    *c = '_';
    c = strchr(c, '/');
  }
  printf("%s\n", ipc_image);
  strcpy(ipc_file, "ipc/");
  strcat(ipc_file, ipc_image);
  strcat(ipc_file, ".txt");
  mkdir("ipc", 0755);
  args.ipc_file = fopen(ipc_file, "w");
#endif

#ifndef CONFIG_NO_DIFFTEST
  if (args.refdrive_trace_name)
    difftest_refdrive_trace_configure(args);
#else
  if (args.refdrive_trace_name)
    throw std::runtime_error("RefDriveTrace requires a DiffTest-enabled executable");
#endif
  return args;
}
