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
#ifndef __XDMA_RELAY_WIRE_H__
#define __XDMA_RELAY_WIRE_H__
#include <algorithm>
#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>
#ifndef NO_ZSTD_COMPRESSION
#include <zstd.h>
#endif

namespace xdma_relay {
inline volatile sig_atomic_t cancelled = 0;
constexpr uint32_t MAGIC = 0x58445231;
constexpr uint32_t MAX_BLOCK = 4 * 1024 * 1024;
constexpr uint32_t MAX_PACKET = 1024 * 1024;
constexpr uint32_t READ32 = 1, WRITE32 = 2, H2C = 3;

// Stream protocol handshake words on C2H data socket:
//   1 = legacy V1 block() framing
//   2 = V2 self-contained MASK-COL / RAW framed stream (zero-schema, 100% generic)
constexpr uint32_t STREAM_START_V1 = 1;
constexpr uint32_t STREAM_START_V2 = 2;

// V2 frame types
constexpr uint32_t FRAME_EOF = 0;    // payload=0, aux=errno (0=EOF, ETIMEDOUT=idle, else terminal)
constexpr uint32_t FRAME_RAW = 1;    // aux=0 -> raw payload, aux>0 -> ZSTD(raw) of length aux
constexpr uint32_t FRAME_MASK32 = 2; // aux=first_pkt_idx (low 8b), self-contained MASK-COL slab

constexpr uint32_t MAX_FRAME_PKTS = MAX_BLOCK / 768; // 5461 pkts (<= 4 MiB reconstructed)
constexpr uint32_t MAX_WIRE_PAYLOAD = MAX_BLOCK + (MAX_BLOCK / 8) + 65536;
constexpr uint8_t MASK32_MAX_BUCKETS = 127;
constexpr uint8_t MASK32_FLAG_DMASK = 1;
constexpr int MAX_ZSTD_WINDOW_LOG = 23; // 8 MiB explicit decoder window cap

inline void require(bool ok, const char *what) {
  if (!ok)
    throw std::runtime_error(std::string(what) + ": " + strerror(errno ? errno : EPROTO));
}

inline bool io(int fd, void *buffer, size_t size, bool writing) {
  char *p = static_cast<char *>(buffer);
  while (size) {
    if (cancelled) {
      errno = EINTR;
      return false;
    }
    ssize_t n = writing ? send(fd, p, size, MSG_NOSIGNAL) : recv(fd, p, size, 0);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0) {
      if (!n)
        errno = ECONNRESET;
      return false;
    }
    p += n;
    size -= n;
  }
  return true;
}

inline bool put(int fd, uint32_t value) {
  value = htonl(value);
  return io(fd, &value, sizeof(value), true);
}

inline bool get(int fd, uint32_t &value) {
  if (!io(fd, &value, sizeof(value), false))
    return false;
  value = ntohl(value);
  return true;
}

inline std::string token_file(const char *path) {
  require(path && *path, "XDMA relay token file is required");
  std::ifstream file(path, std::ios::binary);
  char bytes[131];
  file.read(bytes, sizeof(bytes));
  std::string token(bytes, file.gcount());
  while (!token.empty() && (token.back() == '\n' || token.back() == '\r'))
    token.pop_back();
  errno = EINVAL;
  require(file.is_open() && token.size() >= 32 && token.size() <= 128, "invalid XDMA relay token file");
  return token;
}

inline bool authenticate(int fd, const std::string &token, bool listener) {
  uint32_t magic = 0, size = 0;
  if (!listener)
    return put(fd, MAGIC) && put(fd, token.size()) && io(fd, const_cast<char *>(token.data()), token.size(), true) &&
           get(fd, magic) && magic == MAGIC && get(fd, size) && size == 0;
  char peer[128];
  bool valid = get(fd, magic) && magic == MAGIC && get(fd, size) && size == token.size() && io(fd, peer, size, false) &&
               memcmp(peer, token.data(), size) == 0;
  return valid && put(fd, MAGIC) && put(fd, 0);
}

inline void socket_timeout(int fd, unsigned seconds = 300) {
  timeval timeout{static_cast<time_t>(seconds), 0};
  require(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0 &&
              setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0,
          "relay socket timeout");
}

inline void tune_socket(int fd, bool is_control) {
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  if (!is_control) {
    int buf = 4 * 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
  }
}

inline sockaddr_in endpoint(const char *ip, unsigned port) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  errno = EINVAL;
  require(port && port <= 65535 && ip && inet_pton(AF_INET, ip, &address.sin_addr) == 1 &&
              address.sin_addr.s_addr != INADDR_ANY,
          "relay requires explicit IPv4 and valid port");
  return address;
}

// Legacy V1 block framing (kept for V1 fallback compatibility)
inline bool block(int fd, const void *data, uint32_t size, bool compress, uint32_t error = 0) {
  std::vector<char> encoded;
#ifndef NO_ZSTD_COMPRESSION
  if (compress && size) {
    encoded.resize(ZSTD_compressBound(size));
    size_t n = ZSTD_compress(encoded.data(), encoded.size(), data, size, 1);
    if (ZSTD_isError(n)) {
      errno = EIO;
      return false;
    }
    if (n < size)
      encoded.resize(n);
    else
      encoded.clear();
  }
#else
  if (compress) {
    errno = ENOTSUP;
    return false;
  }
#endif
  return put(fd, error) && put(fd, size) && put(fd, encoded.size()) &&
         io(fd, encoded.empty() ? const_cast<void *>(data) : encoded.data(), encoded.empty() ? size : encoded.size(),
            true);
}

inline bool block(int fd, std::vector<char> &data, uint32_t &error) {
  uint32_t size, compressed;
  if (!get(fd, error) || !get(fd, size) || !get(fd, compressed))
    return false;
  if (size > MAX_BLOCK || compressed > MAX_BLOCK + MAX_BLOCK / 128 + 1024 || (error && (size || compressed))) {
    errno = EPROTO;
    return false;
  }
  data.resize(size);
  if (!compressed)
    return io(fd, data.data(), size, false);
#ifndef NO_ZSTD_COMPRESSION
  std::vector<char> encoded(compressed);
  if (!io(fd, encoded.data(), compressed, false))
    return false;
  size_t n = ZSTD_decompress(data.data(), size, encoded.data(), compressed);
  if (ZSTD_isError(n) || n != size) {
    errno = EPROTO;
    return false;
  }
  return true;
#else
  errno = ENOTSUP;
  return false;
#endif
}

// V2 framed wire helpers
inline bool send_frame(int fd, uint32_t ftype, uint32_t aux, const void *payload, uint32_t payload_bytes) {
  uint32_t hdr[3] = {htonl(ftype), htonl(payload_bytes), htonl(aux)};
  if (!io(fd, hdr, sizeof(hdr), true))
    return false;
  return payload_bytes == 0 || io(fd, const_cast<void *>(payload), payload_bytes, true);
}

inline bool recv_frame(int fd, uint32_t &ftype, uint32_t &aux, std::vector<uint8_t> &payload) {
  uint32_t hdr[3];
  if (!io(fd, hdr, sizeof(hdr), false))
    return false;
  ftype = ntohl(hdr[0]);
  uint32_t plen = ntohl(hdr[1]);
  aux = ntohl(hdr[2]);
  if (plen > MAX_WIRE_PAYLOAD) {
    errno = EPROTO;
    return false;
  }
  payload.resize(plen);
  return plen == 0 || io(fd, payload.data(), plen, false);
}

// Canonical 768B FpgaPackgeHead layout: 8 * (1B idx + 64B diff + 31B zero pad), all 8 idx equal.
inline bool check_768_canonical(const uint8_t *pkt, uint8_t expected_idx) {
  if (pkt[0] != expected_idx)
    return false;
  static const uint8_t z31[31] = {0};
  for (int b = 0; b < 8; ++b) {
    const uint8_t *e = pkt + b * 96;
    if (e[0] != expected_idx || memcmp(e + 65, z31, 31) != 0)
      return false;
  }
  return true;
}

inline void extract_768_to_512(const uint8_t *pkt, uint8_t *out_512) {
  for (int b = 0; b < 8; ++b)
    memcpy(out_512 + b * 64, pkt + b * 96 + 1, 64);
}

inline void pack_512_to_768(const uint8_t *in_512, uint8_t idx, uint8_t *pkt_768) {
  memset(pkt_768, 0, 768);
  for (int b = 0; b < 8; ++b) {
    pkt_768[b * 96] = idx;
    memcpy(pkt_768 + b * 96 + 1, in_512 + b * 64, 64);
  }
}

inline uint32_t nonzero_mask32(const uint8_t *ch) {
  uint32_t m = 0;
  for (int i = 0; i < 32; ++i)
    if (ch[i] != 0)
      m |= (1u << i);
  return m;
}

inline void put_le32(uint8_t *p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v);
  p[1] = static_cast<uint8_t>(v >> 8);
  p[2] = static_cast<uint8_t>(v >> 16);
  p[3] = static_cast<uint8_t>(v >> 24);
}

inline uint32_t get_le32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

#ifndef NO_ZSTD_COMPRESSION
inline bool zstd_oneshot_compress(ZSTD_CCtx *cctx, const uint8_t *in, size_t sz, std::vector<uint8_t> &out) {
  out.clear();
  if (sz == 0)
    return true;
  if (ZSTD_isError(ZSTD_CCtx_reset(cctx, ZSTD_reset_session_only)))
    return false;
  out.resize(ZSTD_compressBound(sz));
  size_t cn = ZSTD_compress2(cctx, out.data(), out.size(), in, sz);
  if (ZSTD_isError(cn))
    return false;
  out.resize(cn);
  return true;
}

inline bool zstd_oneshot_decompress_exact(ZSTD_DCtx *dctx, const uint8_t *in, size_t in_sz, uint8_t *out,
                                          size_t expected_sz) {
  if (expected_sz == 0)
    return in_sz == 0;
  if (in_sz == 0)
    return false;
  size_t dn = ZSTD_decompressDCtx(dctx, out, expected_sz, in, in_sz);
  return !ZSTD_isError(dn) && dn == expected_sz;
}

// Zero-schema MASK-COL encoder:
// 1. Groups 32B chunks by their 32-bit non-zero byte mask (top-K <= 127 masks per slab).
// 2. Strips all zero bytes inside each hot mask bucket and transposes its non-zero byte lanes,
//    adaptively applying per-lane 1-byte delta whenever delta reduces byte magnitude.
// 3. Stores rare chunks with trailing-zero trimming in a fallback tail.
// 4. Compresses tags + data with 2 one-shot ZSTD calls -> 100% self-contained slab.
inline bool encode_mask32_slab(const uint8_t *raw_pkts, uint32_t npkts, ZSTD_CCtx *cctx, std::vector<uint8_t> &out,
                               uint8_t &first_idx_out, bool adaptive_delta = true) {
  if (npkts == 0 || npkts > MAX_FRAME_PKTS)
    return false;
  first_idx_out = raw_pkts[0];
  for (uint32_t i = 0; i < npkts; ++i) {
    uint8_t expected = static_cast<uint8_t>(first_idx_out + i);
    if (!check_768_canonical(raw_pkts + static_cast<size_t>(i) * 768, expected))
      return false;
  }

  const size_t nch = static_cast<size_t>(npkts) * 16;
  std::vector<uint8_t> chunks(nch * 32);
  std::vector<uint32_t> masks(nch);

  struct HtEntry {
    uint32_t mask = 0;
    uint32_t count = 0;
  };
  std::array<HtEntry, 2048> ht{};
  for (uint32_t i = 0; i < npkts; ++i) {
    extract_768_to_512(raw_pkts + static_cast<size_t>(i) * 768, chunks.data() + static_cast<size_t>(i) * 512);
    for (int c = 0; c < 16; ++c) {
      size_t idx = static_cast<size_t>(i) * 16 + c;
      uint32_t m = nonzero_mask32(chunks.data() + idx * 32);
      masks[idx] = m;
      if (m == 0)
        continue;
      uint32_t h = (m * 2654435761u) >> 21;
      for (int probe = 0; probe < 2048; ++probe) {
        HtEntry &e = ht[(h + probe) & 2047u];
        if (e.count == 0) {
          e.mask = m;
          e.count = 1;
          break;
        }
        if (e.mask == m) {
          e.count++;
          break;
        }
      }
    }
  }

  std::vector<std::pair<uint32_t, uint32_t>> top;
  top.reserve(256);
  for (const auto &e: ht) {
    if (e.count >= 4)
      top.push_back({e.count, e.mask});
  }
  std::sort(top.begin(), top.end(), [](auto a, auto b) { return a.first > b.first; });
  if (top.size() > MASK32_MAX_BUCKETS)
    top.resize(MASK32_MAX_BUCKETS);
  const uint8_t K = static_cast<uint8_t>(top.size());

  std::array<uint32_t, 512> lm_key{};
  std::array<int16_t, 512> lm_val;
  lm_val.fill(-1);
  for (uint8_t k = 0; k < K; ++k) {
    uint32_t m = top[k].second;
    uint32_t h = (m * 2654435761u) >> 23;
    while (lm_val[h] >= 0)
      h = (h + 1) & 511u;
    lm_key[h] = m;
    lm_val[h] = k;
  }

  std::vector<uint8_t> tags;
  tags.reserve(nch);
  std::vector<std::vector<uint8_t>> buckets(K);
  for (uint8_t k = 0; k < K; ++k)
    buckets[k].reserve(static_cast<size_t>(top[k].first) * __builtin_popcount(top[k].second));
  std::vector<uint8_t> fallback;
  fallback.reserve(nch * 4);

  for (size_t idx = 0; idx < nch; ++idx) {
    uint32_t m = masks[idx];
    if (m == 0) {
      tags.push_back(0);
      continue;
    }
    uint32_t h = (m * 2654435761u) >> 23;
    int found = -1;
    while (lm_val[h] >= 0) {
      if (lm_key[h] == m) {
        found = lm_val[h];
        break;
      }
      h = (h + 1) & 511u;
    }
    const uint8_t *ch = chunks.data() + idx * 32;
    if (found >= 0) {
      tags.push_back(static_cast<uint8_t>(33 + found));
      auto &b = buckets[found];
      uint32_t mm = m;
      while (mm) {
        b.push_back(ch[__builtin_ctz(mm)]);
        mm &= mm - 1;
      }
    } else {
      int len = 32;
      while (len > 0 && ch[len - 1] == 0)
        --len;
      tags.push_back(static_cast<uint8_t>(len));
      fallback.insert(fallback.end(), ch, ch + len);
    }
  }

  std::vector<uint8_t> data;
  data.reserve(nch * 16);
  std::vector<uint32_t> dmasks(K, 0);
  for (uint8_t k = 0; k < K; ++k) {
    int w = __builtin_popcount(top[k].second);
    size_t cnt = buckets[k].size() / static_cast<size_t>(w);
    size_t base = data.size();
    data.resize(base + buckets[k].size());
    const uint8_t *src = buckets[k].data();
    uint8_t *dst = data.data() + base;
    uint32_t dm = 0;
    for (int col = 0; col < w; ++col) {
      uint8_t *co = dst + col * cnt;
      bool use_delta = true;
      if (adaptive_delta) {
        size_t d_small = 0, r_small = 0;
        uint8_t prev = 0;
        for (size_t r = 0; r < cnt; ++r) {
          uint8_t v = src[r * w + col];
          uint8_t d = static_cast<uint8_t>(v - prev);
          if (d <= 8 || d >= 248)
            d_small++;
          if (v <= 8 || v >= 248)
            r_small++;
          prev = v;
        }
        use_delta = (d_small > r_small);
      }
      if (use_delta) {
        dm |= (1u << col);
        uint8_t prev = 0;
        for (size_t r = 0; r < cnt; ++r) {
          uint8_t v = src[r * w + col];
          co[r] = static_cast<uint8_t>(v - prev);
          prev = v;
        }
      } else {
        for (size_t r = 0; r < cnt; ++r)
          co[r] = src[r * w + col];
      }
    }
    dmasks[k] = dm;
  }
  data.insert(data.end(), fallback.begin(), fallback.end());

  std::vector<uint8_t> tags_comp, data_comp;
  if (!zstd_oneshot_compress(cctx, tags.data(), tags.size(), tags_comp) ||
      !zstd_oneshot_compress(cctx, data.data(), data.size(), data_comp))
    return false;

  const uint8_t flags = MASK32_FLAG_DMASK;
  const size_t meta_bytes = 20 + static_cast<size_t>(K) * 8;
  const size_t total = meta_bytes + tags_comp.size() + data_comp.size();
  if (total > MAX_WIRE_PAYLOAD)
    return false;

  out.resize(total);
  put_le32(out.data() + 0, npkts);
  out[4] = K;
  out[5] = flags;
  out[6] = 0;
  out[7] = 0;
  put_le32(out.data() + 8, static_cast<uint32_t>(tags_comp.size()));
  put_le32(out.data() + 12, static_cast<uint32_t>(data.size()));
  put_le32(out.data() + 16, static_cast<uint32_t>(data_comp.size()));
  uint8_t *mp = out.data() + 20;
  for (uint8_t k = 0; k < K; ++k) {
    put_le32(mp, top[k].second);
    mp += 4;
  }
  for (uint8_t k = 0; k < K; ++k) {
    put_le32(mp, dmasks[k]);
    mp += 4;
  }
  if (!tags_comp.empty())
    memcpy(mp, tags_comp.data(), tags_comp.size());
  mp += tags_comp.size();
  if (!data_comp.empty())
    memcpy(mp, data_comp.data(), data_comp.size());
  return true;
}

// Decode FRAME_MASK32 into contiguous 64B DifftestBatch beats (512 B/pkt) when pack_768 == false,
// or into canonical 768B FpgaPackgeHead packets (with sequence index first_idx + p) when pack_768 == true.
inline bool decode_mask32_impl(const uint8_t *payload, size_t payload_bytes, uint8_t first_idx, ZSTD_DCtx *dctx,
                               std::vector<uint8_t> &out, bool pack_768) {
  if (payload_bytes < 20)
    return false;
  uint32_t npkts = get_le32(payload + 0);
  uint8_t K = payload[4];
  uint8_t flags = payload[5];
  uint32_t tags_comp_sz = get_le32(payload + 8);
  uint32_t data_uncomp_sz = get_le32(payload + 12);
  uint32_t data_comp_sz = get_le32(payload + 16);
  const bool has_dmask = (flags & MASK32_FLAG_DMASK) != 0;
  if (npkts == 0 || npkts > MAX_FRAME_PKTS || K > MASK32_MAX_BUCKETS || (flags & ~MASK32_FLAG_DMASK) != 0)
    return false;
  const size_t nch = static_cast<size_t>(npkts) * 16;
  if (data_uncomp_sz > nch * 32)
    return false;
  const size_t meta_bytes = 20 + static_cast<size_t>(K) * (has_dmask ? 8 : 4);
  if (meta_bytes > payload_bytes || tags_comp_sz > payload_bytes - meta_bytes ||
      data_comp_sz != payload_bytes - meta_bytes - tags_comp_sz)
    return false;

  std::array<uint32_t, MASK32_MAX_BUCKETS> masks{};
  std::array<uint32_t, MASK32_MAX_BUCKETS> dmasks{};
  std::array<int, MASK32_MAX_BUCKETS> widths{};
  const uint8_t *mp = payload + 20;
  for (uint8_t k = 0; k < K; ++k) {
    masks[k] = get_le32(mp);
    mp += 4;
    if (masks[k] == 0)
      return false;
    widths[k] = __builtin_popcount(masks[k]);
  }
  for (uint8_t k = 0; k < K; ++k) {
    if (has_dmask) {
      dmasks[k] = get_le32(mp);
      mp += 4;
    } else {
      dmasks[k] = ~uint32_t(0);
    }
  }
  const uint8_t *tags_comp = mp;
  const uint8_t *data_comp = mp + tags_comp_sz;

  std::vector<uint8_t> tags(nch);
  std::vector<uint8_t> data(data_uncomp_sz);
  if (!zstd_oneshot_decompress_exact(dctx, tags_comp, tags_comp_sz, tags.data(), nch) ||
      !zstd_oneshot_decompress_exact(dctx, data_comp, data_comp_sz, data.data(), data_uncomp_sz))
    return false;

  std::array<size_t, MASK32_MAX_BUCKETS> bcnt{};
  size_t fb_expected = 0;
  for (size_t i = 0; i < nch; ++i) {
    uint8_t tg = tags[i];
    if (tg == 0)
      continue;
    if (tg <= 32) {
      fb_expected += tg;
    } else {
      uint8_t k = static_cast<uint8_t>(tg - 33);
      if (k >= K)
        return false;
      bcnt[k]++;
    }
  }

  std::array<size_t, MASK32_MAX_BUCKETS> boff{};
  size_t cur = 0;
  for (uint8_t k = 0; k < K; ++k) {
    boff[k] = cur;
    size_t bbytes = bcnt[k] * static_cast<size_t>(widths[k]);
    if (bbytes > data_uncomp_sz - cur)
      return false;
    uint32_t dm = dmasks[k];
    for (int col = 0; col < widths[k]; ++col) {
      if ((dm >> col) & 1u) {
        uint8_t *co = data.data() + boff[k] + static_cast<size_t>(col) * bcnt[k];
        uint8_t acc = 0;
        for (size_t r = 0; r < bcnt[k]; ++r) {
          acc = static_cast<uint8_t>(acc + co[r]);
          co[r] = acc;
        }
      }
    }
    cur += bbytes;
  }
  if (data_uncomp_sz - cur != fb_expected)
    return false;

  const uint8_t *fb = data.data() + cur;
  size_t fb_pos = 0;
  std::array<size_t, MASK32_MAX_BUCKETS> row_idx{};
  if (pack_768) {
    out.resize(static_cast<size_t>(npkts) * 768);
    uint8_t p512[512];
    for (uint32_t p = 0; p < npkts; ++p) {
      memset(p512, 0, sizeof(p512));
      for (int c = 0; c < 16; ++c) {
        uint8_t tg = tags[static_cast<size_t>(p) * 16 + c];
        if (tg == 0)
          continue;
        uint8_t *dst = p512 + c * 32;
        if (tg <= 32) {
          memcpy(dst, fb + fb_pos, tg);
          fb_pos += tg;
        } else {
          uint8_t k = static_cast<uint8_t>(tg - 33);
          size_t r = row_idx[k]++;
          size_t cnt = bcnt[k];
          const uint8_t *base = data.data() + boff[k];
          uint32_t mm = masks[k];
          int col = 0;
          while (mm) {
            dst[__builtin_ctz(mm)] = base[static_cast<size_t>(col) * cnt + r];
            col++;
            mm &= mm - 1;
          }
        }
      }
      pack_512_to_768(p512, static_cast<uint8_t>(first_idx + p), out.data() + static_cast<size_t>(p) * 768);
    }
  } else {
    out.assign(static_cast<size_t>(npkts) * 512, 0);
    for (size_t i = 0; i < nch; ++i) {
      uint8_t tg = tags[i];
      if (tg == 0)
        continue;
      uint8_t *dst = out.data() + i * 32;
      if (tg <= 32) {
        memcpy(dst, fb + fb_pos, tg);
        fb_pos += tg;
      } else {
        uint8_t k = static_cast<uint8_t>(tg - 33);
        size_t r = row_idx[k]++;
        size_t cnt = bcnt[k];
        const uint8_t *base = data.data() + boff[k];
        uint32_t mm = masks[k];
        int col = 0;
        while (mm) {
          dst[__builtin_ctz(mm)] = base[static_cast<size_t>(col) * cnt + r];
          col++;
          mm &= mm - 1;
        }
      }
    }
  }
  return fb_pos == fb_expected;
}

inline bool decode_mask32_slab(const uint8_t *payload, size_t payload_bytes, uint8_t first_idx, ZSTD_DCtx *dctx,
                               std::vector<uint8_t> &out_768) {
  return decode_mask32_impl(payload, payload_bytes, first_idx, dctx, out_768, true);
}

inline bool decode_mask32_to_beats(const uint8_t *payload, size_t payload_bytes, ZSTD_DCtx *dctx,
                                   std::vector<uint8_t> &out_beats) {
  return decode_mask32_impl(payload, payload_bytes, 0, dctx, out_beats, false);
}
#endif // NO_ZSTD_COMPRESSION
} // namespace xdma_relay
#endif
