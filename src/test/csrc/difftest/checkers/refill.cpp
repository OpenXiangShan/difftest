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
    // speculated illegal mem access should be ignored
    return STATE_OK;
  }
  for (int i = 0; i < 8; i++) {
    read_goldenmem(paddr + i * 8, &buf, 8, &flag_buf);
    if ((probe.mask & (1 << i)) && probe.data[i] != *((uint64_t *)buf)) {
#ifdef CONFIG_DIFFTEST_CMOINVALEVENT
      if (state->cmo_inval_event_set.find(paddr) != state->cmo_inval_event_set.end()) {
        // If the data inconsistency occurs in the cache block operated by CBO.INVAL,
        // it is considered reasonable and the DUT data is used to update goldenMem.
        Info("INFO: Sync GoldenMem using refill Data from DUT (Because of CBO.INVAL):\n");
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
        update_goldenmem(paddr, (void *)probe.data, 0xffffffffffffffffUL, 64);
        proxy->ref_memcpy(paddr, (void *)probe.data, 64, DUT_TO_REF);
        state->cmo_inval_event_set.erase(paddr);
        return STATE_OK;
      } else {
#endif // CONFIG_DIFFTEST_CMOINVALEVENT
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
          const uint64_t refill_bytes = refill_mask_to_bytes(probe.mask);
          update_goldenmem(paddr, (void *)probe.data, refill_bytes, 64);
          sync_ref_masked(proxy, paddr, probe.data, refill_bytes);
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
#ifdef CONFIG_DIFFTEST_CMOINVALEVENT
      }
#endif // CONFIG_DIFFTEST_CMOINVALEVENT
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
  state->cmo_inval_event_set.insert(probe.addr);
  return STATE_OK;
}
#endif // CONFIG_DIFFTEST_CMOINVALEVENT

#endif // CONFIG_DIFFTEST_REFILLEVENT
