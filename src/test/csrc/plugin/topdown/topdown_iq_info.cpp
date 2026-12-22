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

static bool get_ideal_issue_time(int idx, int entries_num, const TopdownIQInfoFrame *in) {
  const auto &entry = in[idx];
  if (!entry.valid) {
    return false;
  }
  if (entry.issued) {
    return true;
  }
  if (!entry.srcReady || !entry.pipeNum) {
    return false;
  }

  // Once all issue slots are taken, additional older entries cannot change the result.
  unsigned slots = entry.pipeNum;
  for (int j = 0; j < entries_num; j++) {
    const auto &other = in[j];
    if (j == idx || !other.valid || !other.srcReady || other.issued || other.futype != entry.futype) {
      continue;
    }
    const bool older = (other.robFlag != entry.robFlag) ^ (other.robIdx < entry.robIdx);
    if (older && --slots == 0) {
      return false;
    }
  }
  return true;
}

} // namespace

extern "C" void topdown_iq_info_dpic(unsigned int entries_num, const svBitVecVal *in_bits, svBitVecVal *out_bits) {
  const auto *in = reinterpret_cast<const TopdownIQInfoFrame *>(in_bits);
  auto *out = reinterpret_cast<TopdownExtendedIQInfoFrame *>(out_bits);

  topdown_zero_bytes(out_bits, entries_num * sizeof(TopdownExtendedIQInfoFrame));
  for (unsigned int i = 0; i < entries_num; i++) {
    out[i].idealIssueTime = get_ideal_issue_time(i, entries_num, in);
  }
}
