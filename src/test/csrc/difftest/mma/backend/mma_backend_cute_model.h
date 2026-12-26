/***************************************************************************************
* Copyright (c) 2020-2026 Institute of Computing Technology, Chinese Academy of Sciences
* Copyright (c) 2026 Beijing Institute of Open Source Chip (BOSC)
*
* DiffTest is licensed under Mulan PSL v2.
* You can use this software according to the terms and conditions of the Mulan PSL v2.
* You may obtain a copy of Mulan PSL v2 at:
*          http://license.coscl.org.cn/MulanPSL2
* THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND.
***************************************************************************************/

#ifndef __MMA_BACKEND_CUTE_MODEL_H__
#define __MMA_BACKEND_CUTE_MODEL_H__

#include <stdint.h>

#ifdef __CUDACC__
#define CUTE_MMA_HOST_DEVICE __host__ __device__
#else
#define CUTE_MMA_HOST_DEVICE
#endif

namespace cute_mma_model {

// FPEv3 retains two low bits below the FP32 significand during alignment.
static constexpr int kFp32GuardBits = 2;

enum class FloatFormat : uint8_t {
  Fp8E5M2,
  Fp8E4M3,
  Fp16,
  Bf16,
  Tf32,
};

struct RawFloat {
  bool sign;
  int exponent;
  uint32_t significand;
  bool is_nan;
  bool is_inf;
  bool is_zero;
};

struct ProductTerm {
  bool sign;
  int exponent_token;
  uint32_t significand;
  bool is_nan;
  bool is_inf;
};

struct ExceptionFlags {
  bool has_nan;
  bool has_pos_inf;
  bool has_neg_inf;
};

CUTE_MMA_HOST_DEVICE static constexpr int source_bytes(FloatFormat format) {
  return format == FloatFormat::Fp8E5M2 || format == FloatFormat::Fp8E4M3 ? 1
         : format == FloatFormat::Fp16 || format == FloatFormat::Bf16     ? 2
         : format == FloatFormat::Tf32                                    ? 4
                                                                          : 0;
}

CUTE_MMA_HOST_DEVICE static inline bool uses_second_product_half(FloatFormat format) {
  return format == FloatFormat::Fp8E5M2 || format == FloatFormat::Fp8E4M3;
}

CUTE_MMA_HOST_DEVICE static inline uint32_t load_little_endian(const uint8_t *data, int bytes) {
  // MMA operand buffers and row strides preserve source element alignment.
  switch (bytes) {
    case 1: return *data;
    case 2: return *reinterpret_cast<const uint16_t *>(data);
    case 4: return *reinterpret_cast<const uint32_t *>(data);
  }
  return 0;
}

CUTE_MMA_HOST_DEVICE static inline RawFloat decode_ieee(uint32_t bits, int exp_bits, int mantissa_bits) {
  RawFloat result = {};
  const uint32_t exp_mask = (1u << exp_bits) - 1u;
  const uint32_t mantissa_mask = (1u << mantissa_bits) - 1u;
  const uint32_t raw_exp = (bits >> mantissa_bits) & exp_mask;
  const uint32_t raw_mantissa = bits & mantissa_mask;
  const int bias = (1 << (exp_bits - 1)) - 1;

  result.sign = ((bits >> (exp_bits + mantissa_bits)) & 1u) != 0;
  result.exponent = static_cast<int>(raw_exp == 0 ? 1 : raw_exp) - bias;
  result.significand = (raw_exp == 0 ? 0u : (1u << mantissa_bits)) | raw_mantissa;
  result.is_nan = raw_exp == exp_mask && raw_mantissa != 0;
  result.is_inf = raw_exp == exp_mask && raw_mantissa == 0;
  result.is_zero = raw_exp == 0 && raw_mantissa == 0;
  return result;
}

CUTE_MMA_HOST_DEVICE static inline RawFloat decode_source(uint32_t bits, FloatFormat format) {
  RawFloat result = {};
  switch (format) {
    case FloatFormat::Fp8E5M2:
      result = decode_ieee(bits, 5, 2);
      result.significand <<= 8;
      break;
    case FloatFormat::Fp8E4M3:
      result = decode_ieee(bits, 4, 3);
      result.is_nan = (bits & 0x7fu) == 0x7fu;
      result.is_inf = false;
      result.significand <<= 7;
      break;
    case FloatFormat::Fp16: result = decode_ieee(bits, 5, 10); break;
    case FloatFormat::Bf16:
      result = decode_ieee(bits, 8, 7);
      result.significand <<= 3;
      break;
    case FloatFormat::Tf32: result = decode_ieee(bits >> 13, 8, 10); break;
  }
  return result;
}

CUTE_MMA_HOST_DEVICE static inline RawFloat decode_fp32(uint32_t bits) {
  return decode_ieee(bits, 8, 23);
}

CUTE_MMA_HOST_DEVICE static inline ProductTerm multiply(const RawFloat &a, const RawFloat &b) {
  ProductTerm result = {};
  result.sign = a.sign != b.sign;
  result.exponent_token = (a.is_zero || b.is_zero) ? 0 : a.exponent + b.exponent + 511;
  result.significand = a.significand * b.significand;
  result.is_nan = a.is_nan || b.is_nan || (a.is_inf && b.is_zero) || (b.is_inf && a.is_zero);
  result.is_inf = (!a.is_zero && b.is_inf) || (!b.is_zero && a.is_inf);
  return result;
}

CUTE_MMA_HOST_DEVICE static inline void update_exceptions(ExceptionFlags *flags, const ProductTerm &term) {
  flags->has_nan = flags->has_nan || term.is_nan;
  flags->has_pos_inf = flags->has_pos_inf || (term.is_inf && !term.sign);
  flags->has_neg_inf = flags->has_neg_inf || (term.is_inf && term.sign);
}

CUTE_MMA_HOST_DEVICE static inline int64_t wrap_signed(int64_t value, int width) {
  const uint64_t mask = (1ull << width) - 1ull;
  const uint64_t sign_bit = 1ull << (width - 1);
  const uint64_t bits = static_cast<uint64_t>(value) & mask;
  if ((bits & sign_bit) == 0) {
    return static_cast<int64_t>(bits);
  }
  return -static_cast<int64_t>(((~bits) & mask) + 1ull);
}

CUTE_MMA_HOST_DEVICE static inline int64_t fixed_add(int64_t lhs, int64_t rhs, int width) {
  return wrap_signed(lhs + rhs, width);
}

CUTE_MMA_HOST_DEVICE static inline int32_t decode_int8(uint8_t bits, bool is_signed) {
  return is_signed ? static_cast<int32_t>(bits ^ 0x80u) - 0x80 : static_cast<int32_t>(bits);
}

CUTE_MMA_HOST_DEVICE static inline int64_t add_int32(int64_t lhs, int64_t rhs, bool saturate) {
  const int64_t result = lhs + rhs;
  if (saturate) {
    if (result > INT32_MAX)
      return INT32_MAX;
    if (result < INT32_MIN)
      return INT32_MIN;
    return result;
  }
  return wrap_signed(result, 32);
}

// Follow CUTE Pipe2/3/4: four-product groups, independent half reductions,
// first half plus C, then second half. Apply sat at the two 32-bit add boundaries.
CUTE_MMA_HOST_DEVICE static inline uint32_t reduce_int32_chunk(bool src1_signed, bool src2_signed, const uint8_t *src1,
                                                               const uint8_t *src2, int valid_lanes,
                                                               int reduce_width_bytes, uint32_t c_bits,
                                                               bool saturate = false) {
  const int lane_capacity = reduce_width_bytes;
  if (valid_lanes > lane_capacity) {
    valid_lanes = lane_capacity;
  }

  const int groups_per_half = reduce_width_bytes / 8;
  int64_t first_half = 0;
  int64_t second_half = 0;

  for (int group = 0; group < groups_per_half * 2; ++group) {
    int64_t group_sum = 0;
    for (int offset = 0; offset < 4; ++offset) {
      const int lane = group * 4 + offset;
      int64_t product = 0;
      if (lane < valid_lanes) {
        const int32_t a = decode_int8(src1[lane], src1_signed);
        const int32_t b = decode_int8(src2[lane], src2_signed);
        product = static_cast<int64_t>(a) * b;
      }
      // Four 8-bit products fit in 28 bits for every signedness combination.
      group_sum += product;
    }

    if (group < groups_per_half) {
      first_half = fixed_add(first_half, group_sum, 32);
    } else {
      second_half = fixed_add(second_half, group_sum, 32);
    }
  }

  first_half = add_int32(first_half, wrap_signed(c_bits, 32), saturate);
  return static_cast<uint32_t>(add_int32(first_half, second_half, saturate));
}

CUTE_MMA_HOST_DEVICE static inline uint64_t shift_right(uint64_t value, int amount) {
  return amount >= 64 ? 0 : value >> amount;
}

CUTE_MMA_HOST_DEVICE static inline int64_t align_product(const ProductTerm &term, int max_exponent_token) {
  const int shift = max_exponent_token - term.exponent_token;
  const uint64_t magnitude = shift_right(static_cast<uint64_t>(term.significand) << (3 + kFp32GuardBits), shift);
  return term.sign ? -static_cast<int64_t>(magnitude) : static_cast<int64_t>(magnitude);
}

CUTE_MMA_HOST_DEVICE static inline int64_t align_c(const RawFloat &c, int max_exponent_token) {
  const int shift = max_exponent_token - (c.exponent + 511);
  const uint64_t magnitude = shift_right(static_cast<uint64_t>(c.significand) << kFp32GuardBits, shift);
  return c.sign ? -static_cast<int64_t>(magnitude) : static_cast<int64_t>(magnitude);
}

// Rebase the guarded sum for the 32-bit normalizer. Scaling an oversized
// sum drops only bits below the final FP32 significand.
CUTE_MMA_HOST_DEVICE static inline uint32_t rescale_fp32_sum(int64_t sum, int &exponent_token) {
  exponent_token -= kFp32GuardBits;
  while (sum > INT32_MAX || sum < INT32_MIN) {
    sum /= 2;
    ++exponent_token;
  }
  return static_cast<uint32_t>(sum);
}

CUTE_MMA_HOST_DEVICE static inline int leading_zeros_32(uint32_t value) {
#if defined(__CUDA_ARCH__)
  return __clz(value);
#elif defined(__GNUC__) || defined(__clang__)
  return value == 0 ? 32 : __builtin_clz(value);
#else
  int count = 0;
  for (int bit = 31; bit >= 0; --bit) {
    if (((value >> bit) & 1u) != 0) {
      break;
    }
    ++count;
  }
  return count;
#endif
}

CUTE_MMA_HOST_DEVICE static inline uint32_t normalize_fp32(uint32_t reduce_bits, int max_exponent_token) {
  const bool sign = (reduce_bits & 0x80000000u) != 0;
  const uint32_t unsigned_sig = sign ? (~reduce_bits + 1u) : reduce_bits;
  const int leading_zeros = leading_zeros_32(unsigned_sig);
  const int shift_exp = max_exponent_token - 511 - leading_zeros + 8;
  const uint32_t shift_mantissa =
      leading_zeros > 8 ? unsigned_sig << (leading_zeros - 8) : unsigned_sig >> (8 - leading_zeros);

  uint32_t result_exp;
  if (shift_exp < -126) {
    result_exp = 0;
  } else if (shift_exp > 127) {
    result_exp = 255;
  } else {
    result_exp = static_cast<uint32_t>(shift_exp + 127);
  }

  uint32_t result_sig;
  if (shift_exp < -149) {
    result_sig = 0;
  } else if (shift_exp < -126) {
    result_sig = (shift_mantissa & 0x00ffffffu) >> (-126 - shift_exp);
  } else if (shift_exp > 127) {
    result_sig = 0;
  } else {
    result_sig = shift_mantissa & 0x00ffffffu;
  }

  return (static_cast<uint32_t>(sign) << 31) | (result_exp << 23) | (result_sig & 0x007fffffu);
}

// Functionally models one CUTE ReducePE input vector. Missing tail lanes are +0.
CUTE_MMA_HOST_DEVICE static inline uint32_t reduce_fp32_chunk(FloatFormat format, const uint8_t *src1,
                                                              const uint8_t *src2, int valid_lanes,
                                                              int reduce_width_bytes, uint32_t c_bits) {
  const int elem_bytes = source_bytes(format);
  const int lane_capacity = reduce_width_bytes / elem_bytes;
  if (valid_lanes > lane_capacity) {
    valid_lanes = lane_capacity;
  }

  const RawFloat c = decode_fp32(c_bits);
  int max_exponent_token = c.exponent + 511;
  ExceptionFlags exceptions = {c.is_nan, c.is_inf && !c.sign, c.is_inf && c.sign};

  for (int lane = 0; lane < valid_lanes; ++lane) {
    const RawFloat a = decode_source(load_little_endian(src1 + lane * elem_bytes, elem_bytes), format);
    const RawFloat b = decode_source(load_little_endian(src2 + lane * elem_bytes, elem_bytes), format);
    const ProductTerm product = multiply(a, b);
    if (product.exponent_token > max_exponent_token) {
      max_exponent_token = product.exponent_token;
    }
    update_exceptions(&exceptions, product);
  }

  const int groups_per_half = reduce_width_bytes / 8;
  const int group_count = uses_second_product_half(format) ? groups_per_half * 2 : groups_per_half;
  int64_t first_half = 0;
  int64_t second_half = 0;

  for (int group = 0; group < group_count; ++group) {
    int64_t group_sum = 0;
    for (int offset = 0; offset < 4; ++offset) {
      const int lane = group * 4 + offset;
      int64_t aligned = 0;
      if (lane < valid_lanes) {
        const RawFloat a = decode_source(load_little_endian(src1 + lane * elem_bytes, elem_bytes), format);
        const RawFloat b = decode_source(load_little_endian(src2 + lane * elem_bytes, elem_bytes), format);
        aligned = align_product(multiply(a, b), max_exponent_token);
      }
#if defined(__CUDA_ARCH__)
      group_sum += aligned;
#else
      group_sum = fixed_add(group_sum, aligned, 28 + kFp32GuardBits);
#endif
    }

    if (group < groups_per_half) {
      first_half += group_sum;
    } else {
      second_half += group_sum;
    }
  }

  first_half += align_c(c, max_exponent_token);
  const int64_t sum = uses_second_product_half(format) ? first_half + second_half : first_half;
  const uint32_t reduce_bits = rescale_fp32_sum(sum, max_exponent_token);

  if (exceptions.has_nan || (exceptions.has_pos_inf && exceptions.has_neg_inf)) {
    return 0x7fc00000u;
  }
  if (exceptions.has_pos_inf) {
    return 0x7f800000u;
  }
  if (exceptions.has_neg_inf) {
    return 0xff800000u;
  }
  if (reduce_bits == 0) {
    return 0;
  }
  return normalize_fp32(reduce_bits, max_exponent_token);
}

enum class ScaledFormat : uint8_t {
  NvFp4,
  MxFp4,
  MxInt4,
  MxFp8E5M2,
  MxFp8E4M3
};

CUTE_MMA_HOST_DEVICE static inline int scale_group_size(ScaledFormat format) {
  return format == ScaledFormat::NvFp4 ? 16 : 32;
}

CUTE_MMA_HOST_DEVICE static inline int min_int(int lhs, int rhs) {
  return lhs < rhs ? lhs : rhs;
}

CUTE_MMA_HOST_DEVICE static inline int max_int(int lhs, int rhs) {
  return lhs > rhs ? lhs : rhs;
}

CUTE_MMA_HOST_DEVICE static inline int leading_zeros_64(uint64_t value) {
#if defined(__CUDA_ARCH__)
  return __clzll(value);
#elif defined(__GNUC__) || defined(__clang__)
  return value == 0 ? 64 : __builtin_clzll(value);
#else
  int count = 0;
  for (int bit = 63; bit >= 0; --bit) {
    if (((value >> bit) & 1u) != 0)
      break;
    ++count;
  }
  return count;
#endif
}

CUTE_MMA_HOST_DEVICE static inline uint32_t scaled_result(int64_t sum, int exponent, int binary_point,
                                                          const ExceptionFlags &flags) {
  if (flags.has_nan || (flags.has_pos_inf && flags.has_neg_inf))
    return 0x7fc00000u;
  if (flags.has_pos_inf || flags.has_neg_inf)
    return flags.has_neg_inf ? 0xff800000u : 0x7f800000u;
  if (!sum)
    return 0;
  const uint64_t mag = sum < 0 ? -sum : sum;
  const int top = 63 - leading_zeros_64(mag);
  exponent = wrap_signed(exponent + top - binary_point, 10);
  const uint32_t sig = top >= 23 ? mag >> (top - 23) : mag << (23 - top);
  const uint32_t value = exponent <= 0     ? shift_right(sig, 1 - exponent)
                         : exponent >= 255 ? 0x7f800000u
                                           : (uint32_t(exponent) << 23) | (sig & 0x7fffffu);
  return value && sum < 0 ? value | 0x80000000u : value;
}

CUTE_MMA_HOST_DEVICE static inline int signed_nibble(const uint8_t *row, int lane, bool integer) {
  const unsigned code = (row[lane / 2] >> (4 * (lane % 2))) & 15;
  if (integer)
    return static_cast<int>(code ^ 8) - 8;
  int twice_e2m1 = 0;
  switch (code & 7) {
    case 1: twice_e2m1 = 1; break;
    case 2: twice_e2m1 = 2; break;
    case 3: twice_e2m1 = 3; break;
    case 4: twice_e2m1 = 4; break;
    case 5: twice_e2m1 = 6; break;
    case 6: twice_e2m1 = 8; break;
    case 7: twice_e2m1 = 12; break;
    default: break;
  }
  return (code & 8 ? -1 : 1) * twice_e2m1;
}

CUTE_MMA_HOST_DEVICE static inline uint32_t scaled_chunk(ScaledFormat format, const uint8_t *a, const uint8_t *b,
                                                         const uint8_t *sa, const uint8_t *sb, int lanes, int width,
                                                         uint32_t c_bits) {
  const RawFloat c = decode_fp32(c_bits);
  ExceptionFlags flags = {c.is_nan, c.is_inf && !c.sign, c.is_inf && c.sign};
  const bool nv = format == ScaledFormat::NvFp4;
  const int group = scale_group_size(format);
  for (int k = 0; k < lanes; k += group) {
    const unsigned mask = nv ? 127 : 255;
    flags.has_nan |= (sa[k / group] & mask) == mask || (sb[k / group] & mask) == mask;
  }
  const int ce = c.exponent + 127;
  int64_t sum = 0;
  if (format <= ScaledFormat::MxInt4) {
    int exponent[8] = {}, mantissa[8] = {}, maximum = 0;
    int dot[8] = {};
    for (int k = 0; k < lanes; ++k) {
      const int product =
          signed_nibble(a, k, format == ScaledFormat::MxInt4) * signed_nibble(b, k, format == ScaledFormat::MxInt4);
      dot[k / 16] += product;
      if (!product)
        continue;
      const int as = sa[k / group], bs = sb[k / group];
      if (nv) {
        if (!(as & 127) || !(bs & 127))
          continue;
        const int ae = (as >> 3) & 15, be = (bs >> 3) & 15;
        exponent[k / 16] = max_int(1, ae) + max_int(1, be);
        mantissa[k / 16] = ((ae ? 8 : 0) + (as & 7)) * ((be ? 8 : 0) + (bs & 7));
      } else {
        exponent[k / 16] = as + bs;
        mantissa[k / 16] = format == ScaledFormat::MxInt4 ? 16 : 64;
      }
      maximum = max_int(maximum, exponent[k / 16]);
    }
    const int bias = nv ? 14 : 254;
    const int c_scale = c.is_zero ? -512 : ce - 127 + bias;
    const bool threshold = !nv && c.is_zero && maximum < 115;
    const bool use_c = c_scale > maximum || !maximum;
    const int shift_base = threshold ? 115 : use_c ? c_scale : maximum;
    const int block_exp = threshold ? -12 : use_c ? ce : maximum - bias + 127;
    for (int i = 0; i < (lanes + 15) / 16; ++i) {
      const int64_t value = wrap_signed(dot[i], 13);
      const uint64_t mag = value < 0 ? -value : value;
      const uint64_t scaled = (mag * mantissa[i]) << 27;
      const int64_t term = shift_right(scaled, (shift_base - exponent[i]) & 511);
      sum += value < 0 ? -term : term;
    }
    const int64_t cterm = shift_right(uint64_t(c.significand) << 12, (shift_base - c_scale) & 511);
    return scaled_result(sum + (c.sign ? -cterm : cterm), block_exp, 35, flags);
  }
  const FloatFormat fmt = format == ScaledFormat::MxFp8E5M2 ? FloatFormat::Fp8E5M2 : FloatFormat::Fp8E4M3;
  const int bias = format == ScaledFormat::MxFp8E5M2 ? 30 : 14;
  ProductTerm products[64] = {};
  int peak[2] = {}, scale[2] = {}, threshold[2] = {};
  for (int k = 0; k < lanes; ++k) {
    auto &v = products[k];
    v = multiply(decode_source(a[k], fmt), decode_source(b[k], fmt));
    update_exceptions(&flags, v);
    if (v.exponent_token) {
      v.exponent_token += bias - 511;
      peak[k / (width / 2)] = max_int(peak[k / (width / 2)], v.exponent_token);
      scale[k / 32] = sa[k / 32] + sb[k / 32];
    }
  }
  if (width == 32)
    scale[1] = scale[0];
  int common = c.is_zero ? -512 : ce + bias - 127;
  bool tiny = c.is_zero;
  for (int h = 0; h < 2; ++h) {
    threshold[h] = wrap_signed(248 + bias - 127 - scale[h], 10);
    tiny &= threshold[h] > peak[h];
    scale[h] = wrap_signed(scale[h] - 254, 9);
    if (peak[h])
      common = max_int(common, peak[h] + scale[h]);
  }
  for (int k = 0; k < lanes; ++k) {
    const int h = k / (width / 2);
    const int local = (tiny ? threshold[h] : common - scale[h]) & 1023;
    const auto &v = products[k];
    const int shift = local >= 128 ? 31 : min_int(31, max_int(0, (local - v.exponent_token) & 127));
    const int64_t term = (uint64_t(v.significand) << (3 + kFp32GuardBits)) >> shift;
    sum += v.sign ? -term : term;
  }
  const int64_t cterm =
      shift_right(uint64_t(c.significand) << kFp32GuardBits, min_int(31, max_int(0, common - (ce + bias - 127))));
  return scaled_result(sum + (c.sign ? -cterm : cterm), tiny ? -6 : common - bias + 127, 23 + kFp32GuardBits, flags);
}

} // namespace cute_mma_model

#undef CUTE_MMA_HOST_DEVICE

#endif // __MMA_BACKEND_CUTE_MODEL_H__
