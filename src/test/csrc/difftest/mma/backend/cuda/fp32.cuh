/***************************************************************************************
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
* Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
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

#ifndef __MMA_CUDA_FP32_H__
#define __MMA_CUDA_FP32_H__

#include "mma/backend/mma_backend.h"
#include "mma/backend/mma_backend_cute_model.h"

namespace cute_mma_cuda {

using namespace cute_mma_model;

// Keep each decoded operand in one shared-memory word. The low half contains
// an 11-bit significand, sign and flags. The high half holds a biased exponent.
struct SharedSource {
  uint32_t bits;
  static constexpr unsigned sign = 1u << 11, nan = 1u << 12, inf = 1u << 13, zero = 1u << 14;
  static constexpr unsigned sig_mask = sign - 1;

  __device__ void load(FloatFormat format, const uint8_t *base, int row, int k, bool valid) {
    const int bytes = source_bytes(format);
    const auto raw = valid ? load_little_endian(base + row * kMmaSourceRowBytes + k * bytes, bytes) : 0;
    const RawFloat x = decode_source(raw, format);
    // A zero operand must not raise the shared exponent. With one exponent
    // field zero the sum is <= 384, below even the smallest FP32 C token.
    const unsigned exponent = x.is_zero ? 0 : x.exponent + 256;
    bits = (exponent << 16) | (x.is_zero ? zero : 0) | (x.is_inf ? inf : 0) | (x.is_nan ? nan : 0) |
           (x.sign ? sign : 0) | x.significand;
  }

  // No carry from the two 15-bit payloads. Convert bias 2*256 to 511.
  __device__ int product_exponent(SharedSource other) const {
    return int((bits + other.bits) >> 16) - 1;
  }
};

template <int N>
__device__ __forceinline__ uint32_t reduce_shared(const SharedSource *a, const SharedSource *b, uint32_t c_bits) {
  using S = SharedSource;
  const RawFloat c = decode_fp32(c_bits);
  int exponent = c.exponent + 511;
  // Bit 0 records NaN and bits 1 and 2 record positive and negative infinity.
  uint32_t special = c.is_nan | (c.is_inf ? 2u << c.sign : 0u);
#pragma unroll 8
  for (int k = 0; k < N; ++k) {
    const auto x = a[k].bits, y = b[k].bits;
    exponent = max(exponent, a[k].product_exponent(b[k]));
    const auto flags = x | y;
    if (flags & (S::nan | S::inf)) {
      const bool invalid = flags & (S::nan | S::zero);
      special |= invalid ? 1u : ((x ^ y) & S::sign ? 4u : 2u);
    }
  }

  // Re-read the shared operands so the first pass only needs the exponent and flags.
  // As in align_product, a shift past the magnitude produces zero. Bit 31 is always clear.
  int64_t sum = align_c(c, exponent);
#pragma unroll 8
  for (int k = 0; k < N; ++k) {
    const auto x = a[k].bits, y = b[k].bits;
    const int shift = exponent - a[k].product_exponent(b[k]);
    const uint32_t magnitude = ((x & S::sig_mask) * (y & S::sig_mask)) << (3 + kFp32GuardBits);
    const int term = magnitude >> min(shift, 31);
    sum += ((x ^ y) & S::sign) ? -term : term;
  }

  if ((special & 1) || (special & 6) == 6)
    return 0x7fc00000u;
  if (special & 2)
    return 0x7f800000u;
  if (special & 4)
    return 0xff800000u;
  const uint32_t result = rescale_fp32_sum(sum, exponent);
  return result ? normalize_fp32(result, exponent) : 0;
}

} // namespace cute_mma_cuda

#endif
