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
// Unit & loopback regression tests for zero-schema MASK-COL XDMA relay (Commit 1).
#include "wire.h"
#include "xdma_relay.h"
#include <arpa/inet.h>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace xdma_relay;

static std::vector<uint8_t> make_canonical_pkts(const std::vector<uint8_t> &indices) {
  std::vector<uint8_t> out(indices.size() * 768, 0);
  for (size_t i = 0; i < indices.size(); ++i) {
    uint8_t p512[512] = {};
    for (int c = 0; c < 16; ++c) {
      uint8_t *ch = p512 + c * 32;
      if ((c & 3) == 0) {
        // Structured pattern resembling InstrCommit (fixed non-zero mask, monotonic low bytes)
        uint64_t pc = 0x80000000ULL + (i * 16 + c) * 4ULL;
        memcpy(ch + 4, &pc, 5);
        ch[16] = static_cast<uint8_t>((i + c) & 0xff);
        ch[17] = 1;
      } else if ((c & 3) == 1) {
        // Sparse register-like chunk
        ch[0] = static_cast<uint8_t>(c);
        ch[8] = static_cast<uint8_t>((i * 7 + c) & 0xff);
        ch[9] = static_cast<uint8_t>((i >> 1) & 0x3f);
      } else if ((c & 3) == 2 && (i % 5 == 0)) {
        // Rare fallback chunk with unique mask
        ch[(i + c) % 31] = static_cast<uint8_t>(0xa5 ^ i);
        ch[31] = 0x5a;
      }
      // Else all-zero chunk
    }
    pack_512_to_768(p512, indices[i], out.data() + i * 768);
  }
  return out;
}

static uint16_t pick_free_port() {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  assert(fd >= 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = 0;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  assert(bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0);
  socklen_t len = sizeof(addr);
  assert(getsockname(fd, reinterpret_cast<sockaddr *>(&addr), &len) == 0);
  uint16_t port = ntohs(addr.sin_port);
  close(fd);
  return port;
}

static void run_mock_server_test(const char *name, std::function<void(int)> send_stream,
                                 std::function<void(XdmaRelayClient &)> verify_client) {
  char tmpdir[] = "/tmp/maskcol-test-XXXXXX";
  assert(mkdtemp(tmpdir) != nullptr);
  std::string tok_path = std::string(tmpdir) + "/tok";
  std::string token(64, 'k');
  {
    FILE *fp = fopen(tok_path.c_str(), "wb");
    assert(fp && fwrite(token.data(), 1, token.size(), fp) == token.size());
    fclose(fp);
  }
  uint16_t port = pick_free_port();
  setenv("XDMA_RELAY_LISTEN", "127.0.0.1", 1);
  setenv("XDMA_RELAY_PORT", std::to_string(port).c_str(), 1);
  setenv("XDMA_RELAY_TOKEN_FILE", tok_path.c_str(), 1);

  std::thread srv([&]() {
    sockaddr_in addr = endpoint("127.0.0.1", port);
    auto connect_one = [&]() {
      for (int i = 0; i < 100; ++i) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == 0)
          return fd;
        close(fd);
        usleep(10000);
      }
      assert(false);
      return -1;
    };
    int ctrl = connect_one();
    assert(authenticate(ctrl, token, false));
    uint32_t ch = 0, pkt = 0;
    assert(get(ctrl, ch) && get(ctrl, pkt) && ch == 1 && pkt == 768);
    assert(put(ctrl, 0));
    int sfd = connect_one();
    assert(authenticate(sfd, token, false));
    assert(put(sfd, 0) && put(sfd, 0));
    uint32_t start = 0;
    assert(get(sfd, start) && start == STREAM_START_V2);
    send_stream(sfd);
    shutdown(sfd, SHUT_WR);
    // Keep ctrl open until client finishes to catch non-persistent errors!
    char b;
    (void)recv(ctrl, &b, 1, 0);
    close(sfd);
    close(ctrl);
  });

  {
    XdmaRelayClient cli(768, 1);
    verify_client(cli);
  }
  srv.join();
  unlink(tok_path.c_str());
  rmdir(tmpdir);
  printf("PASS [%s]\n", name);
}

static void expect_eproto(const char *name, std::function<void(int)> send_bad) {
  run_mock_server_test(name, std::move(send_bad), [](XdmaRelayClient &cli) {
    uint8_t buf[768];
    errno = 0;
    ssize_t r1 = cli.read(0, buf, sizeof(buf));
    assert(r1 < 0 && errno == EPROTO);
    errno = 0;
    ssize_t r2 = cli.read(0, buf, sizeof(buf));
    assert(r2 < 0 && errno == EPROTO);
  });
}

static void test_codec_roundtrip() {
  ZSTD_CCtx *cctx = ZSTD_createCCtx();
  ZSTD_DCtx *dctx = ZSTD_createDCtx();
  ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, 5);
  ZSTD_DCtx_setParameter(dctx, ZSTD_d_windowLogMax, MAX_ZSTD_WINDOW_LOG);

  // 1. Sequence wraparound: 254, 255, 0, 1, ...
  std::vector<uint8_t> idx;
  for (int i = 0; i < 600; ++i)
    idx.push_back(static_cast<uint8_t>(254 + i));
  auto raw = make_canonical_pkts(idx);
  std::vector<uint8_t> wire, recon;
  uint8_t first_idx = 0;
  assert(encode_mask32_slab(raw.data(), static_cast<uint32_t>(idx.size()), cctx, wire, first_idx, true));
  assert(first_idx == 254);
  assert(decode_mask32_slab(wire.data(), wire.size(), first_idx, dctx, recon));
  assert(recon == raw);

  // 2. Non-canonical packet rejected cleanly by encoder (forces RAW fallback)
  auto bad = make_canonical_pkts({7, 0, 1});
  assert(!encode_mask32_slab(bad.data(), 3, cctx, wire, first_idx, true));

  // 3. Single non-zero pad byte in 31B zero region rejected cleanly
  auto bad_pad = make_canonical_pkts({0, 1});
  bad_pad[768 + 65] = 0x01;
  assert(!encode_mask32_slab(bad_pad.data(), 2, cctx, wire, first_idx, true));

  ZSTD_freeCCtx(cctx);
  ZSTD_freeDCtx(dctx);
  printf("PASS [codec_roundtrip_and_canonical_checks]\n");
}

static void test_malformed_frames() {
  // 1. npkts > MAX_FRAME_PKTS
  expect_eproto("mask32_huge_npkts", [](int fd) {
    std::vector<uint8_t> p(20, 0);
    put_le32(p.data(), MAX_FRAME_PKTS + 1);
    send_frame(fd, FRAME_MASK32, 0, p.data(), p.size());
  });
  // 2. num_masks > MASK32_MAX_BUCKETS (127)
  expect_eproto("mask32_too_many_buckets", [](int fd) {
    std::vector<uint8_t> p(20, 0);
    put_le32(p.data(), 1);
    p[4] = 128;
    send_frame(fd, FRAME_MASK32, 0, p.data(), p.size());
  });
  // 3. zero mask entry in bucket table
  expect_eproto("mask32_zero_mask_entry", [](int fd) {
    std::vector<uint8_t> p(28, 0);
    put_le32(p.data(), 1);
    p[4] = 1;
    p[5] = MASK32_FLAG_DMASK;
    send_frame(fd, FRAME_MASK32, 0, p.data(), p.size());
  });
  // 4. data_uncomp_sz > npkts * 512
  expect_eproto("mask32_data_uncomp_overflow", [](int fd) {
    std::vector<uint8_t> p(20, 0);
    put_le32(p.data(), 1);
    put_le32(p.data() + 12, 513);
    send_frame(fd, FRAME_MASK32, 0, p.data(), p.size());
  });
  // 5. FRAME_RAW aux > MAX_BLOCK
  expect_eproto("raw_huge_aux", [](int fd) {
    uint8_t dummy[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    send_frame(fd, FRAME_RAW, MAX_BLOCK + 1, dummy, sizeof(dummy));
  });
  // 6. Unknown frame type
  expect_eproto("unknown_frame_type", [](int fd) { send_frame(fd, 99, 0, nullptr, 0); });
  // 7. Non-empty FRAME_EOF
  expect_eproto("non_empty_eof", [](int fd) {
    uint8_t b = 0;
    send_frame(fd, FRAME_EOF, 0, &b, 1);
  });
  // 8. Corrupted ZSTD-RAW payload must return persistent EPROTO on repeated reads
  expect_eproto("corrupted_zstd_raw_persistent", [](int fd) {
    uint8_t garbage[16] = {0xde, 0xad, 0xbe, 0xef, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    send_frame(fd, FRAME_RAW, 768, garbage, sizeof(garbage));
  });
}

static void test_timeout_eof_and_terminal_eio() {
  // Timeout retries, then clean persistent EOF
  run_mock_server_test(
      "timeout_and_persistent_eof",
      [](int fd) {
        send_frame(fd, FRAME_EOF, ETIMEDOUT, nullptr, 0);
        send_frame(fd, FRAME_EOF, 0, nullptr, 0);
      },
      [](XdmaRelayClient &cli) {
        uint8_t buf[768];
        errno = 0;
        assert(cli.read(0, buf, sizeof(buf)) < 0 && errno == ETIMEDOUT);
        assert(cli.read(0, buf, sizeof(buf)) == 0);
        assert(cli.read(0, buf, sizeof(buf)) == 0);
      });

  // Terminal EIO persists across consecutive reads while ctrl socket stays open
  run_mock_server_test(
      "terminal_eio_persistence", [](int fd) { send_frame(fd, FRAME_EOF, EIO, nullptr, 0); },
      [](XdmaRelayClient &cli) {
        uint8_t buf[768];
        auto t0 = std::chrono::steady_clock::now();
        errno = 0;
        assert(cli.read(0, buf, sizeof(buf)) < 0 && errno == EIO);
        errno = 0;
        assert(cli.read(0, buf, sizeof(buf)) < 0 && errno == EIO);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        assert(ms < 1000);
      });
}

static void test_daemon_e2e(const char *daemon_bin) {
  char tmpdir[] = "/tmp/maskcol-e2e-XXXXXX";
  assert(mkdtemp(tmpdir) != nullptr);
  std::string dir(tmpdir);
  std::string tok_path = dir + "/tok";
  std::string token(64, 'z');
  {
    FILE *fp = fopen(tok_path.c_str(), "wb");
    assert(fp && fwrite(token.data(), 1, token.size(), fp) == token.size());
    fclose(fp);
  }
  {
    FILE *fp = fopen((dir + "/dev_user").c_str(), "wb");
    std::vector<uint8_t> zeros(4096, 0);
    assert(fp && fwrite(zeros.data(), 1, zeros.size(), fp) == zeros.size());
    fclose(fp);
  }

  // Test 1: Wraparound + restart (7, 0, 1, 2, ..., 255, 0, 1) through real daemon!
  std::vector<uint8_t> seq = {7, 0, 1, 2, 254, 255, 0, 1};
  auto expected = make_canonical_pkts(seq);
  {
    FILE *fp = fopen((dir + "/dev_c2h_0").c_str(), "wb");
    assert(fp && fwrite(expected.data(), 1, expected.size(), fp) == expected.size());
    fclose(fp);
  }
  uint16_t port = pick_free_port();
  setenv("XDMA_RELAY_LISTEN", "127.0.0.1", 1);
  setenv("XDMA_RELAY_PORT", std::to_string(port).c_str(), 1);
  setenv("XDMA_RELAY_TOKEN_FILE", tok_path.c_str(), 1);

  pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    execl(daemon_bin, daemon_bin, "--connect", "127.0.0.1", "--port", std::to_string(port).c_str(), "--token-file",
          tok_path.c_str(), "--device-prefix", (dir + "/dev").c_str(), "--zstd", "--level", "5", "--slab-pkts", "2",
          nullptr);
    _exit(127);
  }
  {
    XdmaRelayClient cli(768, 1);
    std::vector<uint8_t> got;
    uint8_t buf[768 * 4];
    while (true) {
      ssize_t n = cli.read(0, buf, sizeof(buf));
      if (n == 0)
        break;
      assert(n > 0);
      got.insert(got.end(), buf, buf + n);
    }
    assert(got == expected);
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  printf("PASS [daemon_e2e_restart_and_wraparound]\n");

  // Test 1b: Non-768B (1280B) profile with default --slab-pkts 4096 must clamp to <= MAX_BLOCK!
  {
    const size_t pkt_sz = 1280;
    const size_t npkts = 4200; // 5.376 MiB > MAX_BLOCK (4 MiB) -> must split into <= 4 MiB frames
    std::vector<uint8_t> big(npkts * pkt_sz);
    uint32_t rng = 0x12345678u;
    for (size_t i = 0; i < big.size(); ++i) {
      rng = rng * 1664525u + 1013904223u;
      big[i] = static_cast<uint8_t>(rng >> 24);
    }
    FILE *fp = fopen((dir + "/dev_c2h_0").c_str(), "wb");
    assert(fp && fwrite(big.data(), 1, big.size(), fp) == big.size());
    fclose(fp);
    port = pick_free_port();
    setenv("XDMA_RELAY_PORT", std::to_string(port).c_str(), 1);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
      execl(daemon_bin, daemon_bin, "--connect", "127.0.0.1", "--port", std::to_string(port).c_str(), "--token-file",
            tok_path.c_str(), "--device-prefix", (dir + "/dev").c_str(), "--zstd", "--raw", nullptr);
      _exit(127);
    }
    {
      XdmaRelayClient cli(pkt_sz, 1);
      std::vector<uint8_t> got;
      got.reserve(big.size());
      std::vector<uint8_t> buf(pkt_sz * 32);
      while (true) {
        ssize_t n = cli.read(0, buf.data(), buf.size());
        if (n == 0)
          break;
        assert(n > 0);
        got.insert(got.end(), buf.data(), buf.data() + n);
      }
      assert(got == big);
    }
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    printf("PASS [daemon_e2e_1280b_profile_slab_cap]\n");
  }

  // Test 2: Single 768B packet on open FIFO must flush promptly (15ms timer) AND masked-SIGUSR1 exit cleanly!
  unlink((dir + "/dev_c2h_0").c_str());
  assert(mkfifo((dir + "/dev_c2h_0").c_str(), 0600) == 0);
  int fifo_wr = open((dir + "/dev_c2h_0").c_str(), O_RDWR | O_CLOEXEC);
  assert(fifo_wr >= 0);
  port = pick_free_port();
  setenv("XDMA_RELAY_PORT", std::to_string(port).c_str(), 1);

  pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    sigprocmask(SIG_BLOCK, &mask, nullptr);
    execl(daemon_bin, daemon_bin, "--connect", "127.0.0.1", "--port", std::to_string(port).c_str(), "--token-file",
          tok_path.c_str(), "--device-prefix", (dir + "/dev").c_str(), "--zstd", nullptr);
    _exit(127);
  }
  {
    XdmaRelayClient cli(768, 1);
    auto one_pkt = make_canonical_pkts({42});
    assert(write(fifo_wr, one_pkt.data(), one_pkt.size()) == 768);
    auto tf0 = std::chrono::steady_clock::now();
    std::vector<uint8_t> got_one(768);
    size_t rtot = 0;
    while (rtot < 768) {
      ssize_t n = cli.read(0, got_one.data() + rtot, 768 - rtot);
      assert(n > 0);
      rtot += static_cast<size_t>(n);
    }
    auto flush_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - tf0).count();
    assert(got_one == one_pkt);
    assert(flush_ms < 200);
    printf("PASS [daemon_single_packet_idle_flush] (%lld ms)\n", static_cast<long long>(flush_ms));

    std::thread starter([&]() {
      uint8_t b[768];
      (void)cli.read(0, b, sizeof(b));
    });
    usleep(100000);
    cli.stop();
    starter.join();
  }
  auto t0 = std::chrono::steady_clock::now();
  bool exited = false;
  while (std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() < 2000) {
    pid_t r = waitpid(pid, &status, WNOHANG);
    if (r == pid) {
      exited = true;
      break;
    }
    usleep(10000);
  }
  if (!exited) {
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
  }
  close(fifo_wr);
  unlink((dir + "/dev_c2h_0").c_str());
  unlink((dir + "/dev_user").c_str());
  unlink(tok_path.c_str());
  rmdir(tmpdir);
  assert(exited && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  printf("PASS [daemon_masked_sigusr1_fifo_shutdown]\n");
}

int main(int argc, char **argv) {
  test_codec_roundtrip();
  test_malformed_frames();
  test_timeout_eof_and_terminal_eio();
  if (argc >= 2)
    test_daemon_e2e(argv[1]);
  printf("ALL MASK-COL RELAY TESTS PASSED!\n");
  return 0;
}
