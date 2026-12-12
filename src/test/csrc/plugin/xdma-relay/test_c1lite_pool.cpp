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
// Regression test for C1-Lite CompressedSlabPool with zero-schema MASK-COL slabs:
// verifies 1 MiB wraparound ring, Leader + 3 mid-slab fork() Checkers, and FRAME_RAW fallback.
#include "mpool.h"
#include "wire.h"
#include "xdma_relay.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace xdma_relay;

static uint64_t fnv1a_beats(const uint8_t *data, size_t bytes, uint64_t h = 14695981039346656037ULL) {
  for (size_t i = 0; i < bytes; ++i) {
    h ^= data[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static std::vector<uint8_t> make_high_entropy_pkts(size_t npkts) {
  std::vector<uint8_t> out(npkts * 768, 0);
  uint32_t rng = 0x9e3779b9u;
  for (size_t i = 0; i < npkts; ++i) {
    uint8_t p512[512] = {};
    for (int c = 0; c < 16; ++c) {
      uint8_t *ch = p512 + c * 32;
      // High-entropy payload inside canonical 768B packets so compressed slabs exceed 2 MiB on a 1 MiB ring.
      for (int j = 0; j < 20; ++j) {
        rng = rng * 1664525u + 1013904223u;
        ch[j] = static_cast<uint8_t>(rng >> 24);
      }
    }
    pack_512_to_768(p512, static_cast<uint8_t>(i & 0xff), out.data() + i * 768);
  }
  return out;
}

static void test_raw_padding_beats() {
  XdmaRelaySlabDecoder dec;
  ZSTD_CCtx *cctx = ZSTD_createCCtx();
  ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, 3);

  // Build 1 canonical packet with 1 valid beat (beat 0) + 7 transport padding beats (padding[0] == 1)
  std::vector<uint8_t> pkt(768, 0);
  uint8_t want_beat[64];
  for (int i = 0; i < 64; ++i)
    want_beat[i] = static_cast<uint8_t>(0x30 + i);
  for (int b = 0; b < 8; ++b) {
    uint8_t *e = pkt.data() + b * 96;
    e[0] = 7; // packet idx = 7
    if (b == 0) {
      memcpy(e + 1, want_beat, 64);
      e[65] = 0; // valid beat
    } else {
      memset(e + 1, 0xaa, 64);
      e[65] = 1; // transport padding beat -> must be discarded!
    }
  }

  std::vector<uint8_t> beats;
  // Uncompressed FRAME_RAW
  uint64_t aux_raw = static_cast<uint64_t>(7) << 32;
  assert(dec.decode_to_beats(FRAME_RAW, aux_raw, pkt.data(), static_cast<uint32_t>(pkt.size()), beats));
  assert(beats.size() == 64 && memcmp(beats.data(), want_beat, 64) == 0);

  // ZSTD-compressed FRAME_RAW
  std::vector<uint8_t> comp;
  assert(zstd_oneshot_compress(cctx, pkt.data(), pkt.size(), comp));
  uint64_t aux_zstd = 768u | (static_cast<uint64_t>(7) << 32);
  assert(dec.decode_to_beats(FRAME_RAW, aux_zstd, comp.data(), static_cast<uint32_t>(comp.size()), beats));
  assert(beats.size() == 64 && memcmp(beats.data(), want_beat, 64) == 0);

  // Invalid padding flag (> 1) must be rejected with EPROTO
  pkt[96 + 65] = 2;
  errno = 0;
  assert(!dec.decode_to_beats(FRAME_RAW, aux_raw, pkt.data(), static_cast<uint32_t>(pkt.size()), beats));
  assert(errno == EPROTO);

  ZSTD_freeCCtx(cctx);
  printf("PASS [raw_transport_padding_discard_and_reject]\n");
}

static void run_pool_test(const char *label, const std::vector<uint8_t> &raw, size_t slab_pkts, bool inject_raw) {
  const size_t npkts = raw.size() / 768;
  assert(npkts >= 64);

  // Reference: exact 64B beats extracted from every 768B packet
  std::vector<uint8_t> ref_beats(npkts * 512);
  for (size_t i = 0; i < npkts; ++i)
    extract_768_to_512(raw.data() + i * 768, ref_beats.data() + i * 512);
  const size_t total_beats = npkts * 8;
  const uint64_t ref_hash = fnv1a_beats(ref_beats.data(), ref_beats.size());

  // 1 MiB slab ring forces frequent wraparound and backpressure!
  MemoryIdxPool pool(768, 4096, 1u << 20);
  const size_t fork_points[3] = {total_beats / 5 + 3, total_beats / 2 + 11, (total_beats * 3) / 4 + 7};

  // Producer thread: encodes slabs (MASK-COL + optional FRAME_RAW) and publishes to shared pool
  size_t total_ring_written = 0;
  std::thread producer([&]() {
    ZSTD_CCtx *cctx = ZSTD_createCCtx();
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel, 5);
    size_t p = 0;
    size_t slab_idx = 0;
    while (p < npkts) {
      size_t n = std::min(slab_pkts, npkts - p);
      uint8_t want_idx = static_cast<uint8_t>(raw[0] + p);
      if (inject_raw && (slab_idx == 2 || slab_idx == 5)) {
        // Send ZSTD-compressed FRAME_RAW with expected_idx packed in high 32 bits of aux
        std::vector<uint8_t> comp;
        size_t raw_sz = n * 768;
        assert(zstd_oneshot_compress(cctx, raw.data() + p * 768, raw_sz, comp));
        uint64_t aux = static_cast<uint64_t>(raw_sz) | (static_cast<uint64_t>(want_idx) << 32);
        assert(pool.write_slab(FRAME_RAW, aux, comp.data(), static_cast<uint32_t>(comp.size())));
        total_ring_written += comp.size() + 16;
      } else {
        std::vector<uint8_t> wire;
        uint8_t first_idx = 0;
        assert(encode_mask32_slab(raw.data() + p * 768, static_cast<uint32_t>(n), cctx, wire, first_idx, true));
        assert(first_idx == want_idx);
        assert(pool.write_slab(FRAME_MASK32, first_idx, wire.data(), static_cast<uint32_t>(wire.size())));
        total_ring_written += wire.size() + 16;
      }
      p += n;
      slab_idx++;
    }
    ZSTD_freeCCtx(cctx);
  });

  // Leader + 3 mid-slab forked Checkers verify every beat matches ref_beats identically!
  XdmaRelaySlabDecoder leader_dec;
  std::vector<uint8_t> slab_beats;
  std::vector<pid_t> children;
  uint64_t leader_hash = 14695981039346656037ULL;
  size_t beats_seen = 0;
  int next_fork = 0;

  while (beats_seen < total_beats) {
    MemoryIdxPool::SlabView sv;
    if (!pool.read_slab(sv)) {
      std::this_thread::yield();
      continue;
    }
    assert(leader_dec.decode_to_beats(sv.frame_type, sv.aux, sv.payload, sv.payload_bytes, slab_beats));
    pool.advance_slab(sv.aligned_size);

    const size_t n_beats = slab_beats.size() / 64;
    for (size_t b = 0; b < n_beats; ++b) {
      const uint8_t *beat = slab_beats.data() + b * 64;
      assert(memcmp(beat, ref_beats.data() + beats_seen * 64, 64) == 0);
      leader_hash = fnv1a_beats(beat, 64, leader_hash);
      beats_seen++;

      if (next_fork < 3 && beats_seen == fork_points[next_fork]) {
        unsigned rid = pool.add_reader();
        pid_t child = fork();
        assert(child >= 0);
        if (child == 0) {
          pool.enter_reader(rid);
          XdmaRelaySlabDecoder child_dec;
          // Finish remaining beats from inherited CoW slab_beats first!
          size_t c_beats = beats_seen;
          uint64_t c_hash = leader_hash;
          for (size_t rb = b + 1; rb < n_beats; ++rb) {
            const uint8_t *cb = slab_beats.data() + rb * 64;
            if (memcmp(cb, ref_beats.data() + c_beats * 64, 64) != 0)
              _exit(2);
            c_hash = fnv1a_beats(cb, 64, c_hash);
            c_beats++;
          }
          std::vector<uint8_t> c_slab;
          while (c_beats < total_beats) {
            MemoryIdxPool::SlabView csv;
            if (!pool.read_slab(csv)) {
              std::this_thread::yield();
              continue;
            }
            if (!child_dec.decode_to_beats(csv.frame_type, csv.aux, csv.payload, csv.payload_bytes, c_slab))
              _exit(3);
            pool.advance_slab(csv.aligned_size);
            size_t cn = c_slab.size() / 64;
            for (size_t j = 0; j < cn; ++j) {
              const uint8_t *cb = c_slab.data() + j * 64;
              if (memcmp(cb, ref_beats.data() + c_beats * 64, 64) != 0)
                _exit(4);
              c_hash = fnv1a_beats(cb, 64, c_hash);
              c_beats++;
            }
          }
          pool.finish_reader();
          _exit((c_beats == total_beats && c_hash == ref_hash) ? 0 : 5);
        }
        children.push_back(child);
        next_fork++;
      }
    }
  }
  assert(beats_seen == total_beats && leader_hash == ref_hash);
  for (pid_t c: children) {
    int st = 0;
    assert(waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0);
  }
  producer.join();
  assert(total_ring_written > 2u * (1u << 20)); // guarantee real multi-lap 1 MiB wraparound!
  printf("PASS [%s]: %zu pkts (%zu beats, %.2f MiB wrapped through 1 MiB ring), Leader + 3 Checkers exact!\n", label,
         npkts, total_beats, total_ring_written / (1024.0 * 1024.0));
}

int main(int argc, char **argv) {
  test_raw_padding_beats();
  auto syn = make_high_entropy_pkts(8192);
  run_pool_test("high_entropy_mask32_wraparound_fork", syn, 512, false);
  run_pool_test("high_entropy_mask32_plus_raw_fallback", syn, 512, true);

  for (int i = 1; i < argc; ++i) {
    FILE *fp = fopen(argv[i], "rb");
    assert(fp);
    fseek(fp, 0, SEEK_END);
    size_t sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    std::vector<uint8_t> raw(sz);
    assert(fread(raw.data(), 1, sz, fp) == sz);
    fclose(fp);
    raw.resize((raw.size() / 768) * 768);
    run_pool_test(argv[i], raw, 2048, true);
  }
  printf("ALL C1-LITE MASK-COL POOL TESTS PASSED!\n");
  return 0;
}
