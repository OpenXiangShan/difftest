/***************************************************************************************
* Copyright (c) 2020-2025 Institute of Computing Technology, Chinese Academy of Sciences
* Copyright (c) 2025 Beijing Institute of Open Source Chip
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

#include "checkers.h"
#include "goldenmem.h"

#ifdef CONFIG_DIFFTEST_REFILLEVENT
static uint64_t refill_mask_to_bytes(uint8_t mask) {
  uint64_t bytes = 0;
  for (int i = 0; i < 8; i++) {
    if (mask & (1U << i)) {
      bytes |= UINT64_C(0xff) << (i * 8);
    }
  }
  return bytes;
}

static void sync_ref_masked(RefProxy *proxy, uint64_t paddr, const void *data, uint64_t mask) {
  const auto *bytes = static_cast<const uint8_t *>(data);
  for (int i = 0; i < 64;) {
    if (((mask >> i) & 1) == 0) {
      i++;
      continue;
    }
    int stop = i;
    while (stop < 64 && ((mask >> stop) & 1)) {
      stop++;
    }
    proxy->ref_memcpy(paddr + i, const_cast<uint8_t *>(bytes + i), stop - i, DUT_TO_REF);
    i = stop;
  }
}

bool RefillChecker::get_valid(const DifftestRefillEvent &probe) {
  return probe.valid;
}

void RefillChecker::clear_valid(DifftestRefillEvent &probe) {
  probe.valid = 0;
}

int RefillChecker::check(const DifftestRefillEvent &probe) {
  char buf[512];
  char flag_buf[512];
  uint64_t realpaddr = probe.addr;
  uint64_t paddr = probe.addr - probe.addr % 64;
  if (!in_pmem(paddr)) {
#ifdef CONFIG_DIFFTEST_CMOINVALEVENT
    state->cmo_inval_lines.erase(paddr);
#endif
    // speculated illegal mem access should be ignored
    return STATE_OK;
  }
  uint8_t check_mask = probe.mask;
#ifdef CONFIG_DIFFTEST_CMOINVALEVENT
  auto cmo = state->cmo_inval_lines.find(paddr);
  if (cmo != state->cmo_inval_lines.end()) {
    // CBO.INVAL drops dirty cache data, so the line reverts to backing memory on
    // the next refill. Update GoldenMem with all unseen words while skipping bytes
    // already written by REF since CBO.INVAL so younger REF stores are preserved.
    const bool ref_watch = proxy->has_cmo_write_watch();
    uint64_t ref_written = 0;
    if (ref_watch && !proxy->ref_cmo_inval_written(paddr, &ref_written)) {
      Info("Missing REF CBO.INVAL watch for line 0x%" PRIx64 "\n", paddr);
      return STATE_DIFF;
    }
    const uint8_t unseen_mask = probe.mask & ~cmo->second;
    const uint8_t overlap_mask = probe.mask & cmo->second;
    const uint64_t unseen_bytes = refill_mask_to_bytes(unseen_mask);
    const uint64_t ref_sync = unseen_bytes & ~ref_written;
    cmo->second |= probe.mask;

    // Without REF write-watch (legacy REF or gated configs such as SQUASH),
    // preserve the original mismatch-only sync behavior rather than guessing
    // REF writes.
    bool needs_sync = ref_watch;
    for (int i = 0; !needs_sync && i < 8; i++) {
      if ((unseen_mask & (1U << i)) == 0) {
        continue;
      }
      uint64_t gold = 0;
      read_goldenmem(paddr + i * 8, &gold, 8);
      needs_sync = gold != probe.data[i];
    }
    const uint64_t applied_ref_sync = needs_sync ? ref_sync : 0;
    const uint64_t applied_gm_sync = needs_sync ? unseen_bytes : 0;
    if (applied_gm_sync != 0) {
      update_goldenmem(paddr, (void *)probe.data, applied_gm_sync, 64);
    }
    if (applied_ref_sync != 0) {
      sync_ref_masked(proxy, paddr, probe.data, applied_ref_sync);
    }
    if (applied_gm_sync != 0 || applied_ref_sync != 0) {
      Info("INFO: Sync GoldenMem/REF using refill Data from DUT (Because of CBO.INVAL):\n");
      Info("      cacheid=%" PRIu64 ", addr: %" PRIx64 ", mask=%02x, ref_sync=%016" PRIx64 ", gm_sync=%016" PRIx64
           ", ref_kept=%016" PRIx64 "\n",
           index, paddr, probe.mask, applied_ref_sync, applied_gm_sync, ref_written);
    }
    if (cmo->second == 0xff) {
      if (ref_watch) {
        proxy->ref_cmo_inval_release(paddr);
      }
      state->cmo_inval_lines.erase(cmo);
    }
    // Already-seen words in overlapping refills still participate in normal check.
    check_mask = overlap_mask;
    if (check_mask == 0) {
      return STATE_OK;
    }
  }
#endif // CONFIG_DIFFTEST_CMOINVALEVENT
  for (int i = 0; i < 8; i++) {
    read_goldenmem(paddr + i * 8, &buf, 8, &flag_buf);
    if ((check_mask & (1 << i)) && probe.data[i] != *((uint64_t *)buf)) {
#ifdef CONFIG_DIFFTEST_UNCACHEMMSTOREEVENT
      // in multi-core, uncache mm store may cause data inconsistencies.
      // so here needs to override the nemu value with the dut value by cacheline granularity.
      if (*((uint64_t *)flag_buf) != 0) {
        Info("INFO: Sync GoldenMem using refill Data from DUT (Because of uncache main-mem store):\n");
        Info("      cacheid=%d, addr: %lx\n      Gold: ", index, paddr);
        for (int j = 0; j < 8; j++) {
          read_goldenmem(paddr + j * 8, &buf, 8);
          Info("%016lx", *((uint64_t *)buf));
        }
        Info("\n      Core: ");
        for (int j = 0; j < 8; j++) {
          Info("%016lx", probe.data[j]);
        }
        Info("\n");
        const uint64_t check_bytes = refill_mask_to_bytes(check_mask);
        update_goldenmem(paddr, (void *)probe.data, check_bytes, 64);
        sync_ref_masked(proxy, paddr, probe.data, check_bytes);
        return STATE_OK;
      }
#endif // CONFIG_DIFFTEST_UNCACHEMMSTOREEVENT
      Info("cacheid=%d,mask=%x,realpaddr=0x%lx: Refill test failed!\n", index, probe.mask, realpaddr);
      Info("addr: %lx\nGold: ", paddr);
      for (int j = 0; j < 8; j++) {
        read_goldenmem(paddr + j * 8, &buf, 8);
        Info("%016lx", *((uint64_t *)buf));
      }
      Info("\nCore: ");
      for (int j = 0; j < 8; j++) {
        Info("%016lx", probe.data[j]);
      }
      Info("\n");
      return STATE_DIFF;
    }
  }

  return STATE_OK;
}

#ifdef CONFIG_DIFFTEST_CMOINVALEVENT
bool CmoInvalRecorder::get_valid(const DifftestCMOInvalEvent &probe) {
  return probe.valid;
}

void CmoInvalRecorder::clear_valid(DifftestCMOInvalEvent &probe) {
  probe.valid = 0;
}

int CmoInvalRecorder::check(const DifftestCMOInvalEvent &probe) {
#ifdef DEBUG_REFILL
  const uint64_t line = probe.addr & ~UINT64_C(63);
  if (!in_pmem(line)) {
    return STATE_OK;
  }
  if (proxy->has_cmo_write_watch()) {
    // XiangShan drains older instructions before reporting CMO completion.
    proxy->ref_cmo_inval_begin(line);
  }
  state->cmo_inval_lines[line] = 0;
#endif // DEBUG_REFILL
  return STATE_OK;
}
#endif // CONFIG_DIFFTEST_CMOINVALEVENT

#endif // CONFIG_DIFFTEST_REFILLEVENT
