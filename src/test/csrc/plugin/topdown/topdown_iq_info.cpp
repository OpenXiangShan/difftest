/***************************************************************************************
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
* Copyright (c) 2026 Beijing Institute of Open Source Chip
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

#include "topdown_dpi.h"

#include <algorithm>
#include <vector>

namespace {

struct __attribute__((packed)) TopdownIQInfoFrame {
  uint8_t valid;
  uint16_t robIdx;
  uint8_t robFlag;
  uint8_t pipeNum;
  uint8_t cancelSource;
  uint8_t srcReady;
  uint8_t futype;
  uint8_t issued;
};

struct __attribute__((packed)) TopdownExtendedIQInfoFrame {
  uint8_t idealIssueTime;
};

// Semantics-exact bitmap rewrite of the O(N^2) ideal-issue-time scan.
//
// Original per entry i: olderCanIssueNum = |{j != i : (valid_j && srcReady_j)
// && !issued_j && futype_j == futype_i && older(i,j)}| with
// older(i,j) = (robFlag_j != robFlag_i) ^ (robIdx_j < robIdx_i), and
// out[i] = valid_i && ((srcReady_i && olderCanIssueNum < pipeNum_i) || issued_i).
//
// Rewrite: entries are ranked by robIdx once per call (O(N log N)). All masks
// live in rank space: ready[f] = ranks of qualifying entries (valid &&
// srcReady && !issued) with futype f; other[p] = ranks of entries whose robFlag
// parity is p. For entry i, low = ranks of entries with robIdx strictly below
// robIdx_i (a prefix of the sorted order, length kLess[i]). Then
//   (other[!p_i] ^ low) & ready[f_i]
// selects exactly the qualifying same-futype j with older(i,j): same-flag j
// contributes when robIdx_j < robIdx_i (parity term 0, low 1), different-flag j
// when robIdx_j >= robIdx_i (parity 1, low 0). j == i is excluded because its
// parity term is 0 and it is not below itself; same-robIdx ties behave exactly
// like the scalar comparison. robFlag is matched by parity, which equals the
// full-byte comparison for the 1-bit robFlag produced by the RTL bundle
// (TopdownIQInfo.scala: robFlag = Bool). futype is matched as a full byte.
struct TopdownIqBitsets {
  int n = 0, w = 0;
  std::vector<uint64_t> ready, other;  // rank-space masks
  std::vector<int> order;              // entry ids sorted by robIdx
  std::vector<int> kLess;              // per entry: #{j : robIdx_j < robIdx_i}

  void build(int entries_num, const TopdownIQInfoFrame *in) {
    n = entries_num;
    w = (n + 63) / 64;
    ready.assign(256 * w, 0);
    other.assign(2 * w, 0);
    order.resize(n);
    kLess.resize(n);
    for (int i = 0; i < n; i++) order[i] = i;
    std::sort(order.begin(), order.end(),
              [in](int a, int b) { return in[a].robIdx < in[b].robIdx; });
    // kLess[i] = first rank of the equal-robIdx run containing i
    //          = number of entries with strictly smaller robIdx.
    int runStart = 0;
    for (int r = 0; r < n; r++) {
      if (r > 0 && in[order[r]].robIdx != in[order[r - 1]].robIdx) runStart = r;
      kLess[order[r]] = runStart;
    }
    for (int j = 0; j < n; j++) {
      const uint64_t bit = uint64_t{1} << (j & 63);  // j is the rank here
      if (in[order[j]].valid && in[order[j]].srcReady && !in[order[j]].issued) {
        ready[(unsigned)in[order[j]].futype * w + (j >> 6)] |= bit;
      }
      other[(in[order[j]].robFlag & 1) * w + (j >> 6)] |= bit;
    }
  }

  inline int older_count(int i, const TopdownIQInfoFrame *in) const {
    const uint64_t *r = &ready[(unsigned)in[i].futype * w];
    const uint64_t *o = &other[((in[i].robFlag & 1) ^ 1) * w];
    const int k = kLess[i];
    int count = 0;
    for (int word = 0, base = 0; word < w; word++, base += 64) {
      uint64_t lowMask;
      if (k <= base) lowMask = 0;
      else if (k >= base + 64) lowMask = ~uint64_t{0};
      else lowMask = (uint64_t{1} << (k - base)) - 1;
      count += __builtin_popcountll((o[word] ^ lowMask) & r[word]);
    }
    return count;
  }
};

static thread_local TopdownIqBitsets topdown_iq_bits;

static bool get_ideal_issue_time(int idx, int entries_num, const TopdownIQInfoFrame *in) {
  const bool valid = in[idx].valid != 0;
  const bool src_ready = valid && in[idx].srcReady != 0;
  return valid && ((src_ready && topdown_iq_bits.older_count(idx, in) < in[idx].pipeNum) || in[idx].issued);
}
} // namespace

extern "C" void topdown_iq_info_dpic(unsigned int entries_num, const svBitVecVal *in_bits, svBitVecVal *out_bits) {
  const auto *in = reinterpret_cast<const TopdownIQInfoFrame *>(in_bits);
  auto *out = reinterpret_cast<TopdownExtendedIQInfoFrame *>(out_bits);

  topdown_iq_bits.build(entries_num, in);
  topdown_zero_bytes(out_bits, entries_num * sizeof(TopdownExtendedIQInfoFrame));
  for (unsigned int i = 0; i < entries_num; i++) {
    out[i].idealIssueTime = get_ideal_issue_time(i, entries_num, in);
  }
}
