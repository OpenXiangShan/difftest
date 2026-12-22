#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

// Decodes 544-byte Z16 (16-bit halfword zero-mask) wire frames back into
// 768-byte native FpgaPackgeHead frames (24 x 32-byte beats).
class Z16Decoder {
public:
  static constexpr unsigned wire_bytes = 544;
  static constexpr unsigned native_bytes = 768;

  static bool validate_header(const uint8_t *frame, uint8_t expected_seq) {
    const unsigned count = word(frame + 1);
    return frame[0] == expected_seq && frame[3] == 2 && count != 0 && count <= 256 && zero(frame + 4, frame + 32) &&
           zero(frame + 32 + 2 * count, frame + wire_bytes);
  }

  template <typename Emit> bool decode_validated_frame(const uint8_t *frame, Emit &&emit) {
    const unsigned count = word(frame + 1);
    ++wire_sequence;
    for (unsigned i = 0; i < count; ++i) {
      const uint16_t token = word(frame + 32 + 2 * i);
      if (mask == 0) {
        mask = token;
        std::fill_n(native.data() + offset, 32, 0);
      } else {
        if (!token)
          return false;
        const unsigned lane = __builtin_ctz(mask);
        native[offset + 2 * lane] = static_cast<uint8_t>(token);
        native[offset + 2 * lane + 1] = static_cast<uint8_t>(token >> 8);
        mask &= mask - 1;
      }
      if (mask == 0) {
        offset += 32;
        if (offset == native.size()) {
          emit(native.data());
          offset = 0;
        }
      }
    }
    return true;
  }

  template <typename Emit> bool frame(const uint8_t *frame, Emit &&emit) {
    if (!validate_header(frame, wire_sequence))
      return false;
    return decode_validated_frame(frame, std::forward<Emit>(emit));
  }

private:
  static uint16_t word(const uint8_t *bytes) {
    return static_cast<uint16_t>(bytes[0]) | (static_cast<uint16_t>(bytes[1]) << 8);
  }
  static bool zero(const uint8_t *first, const uint8_t *last) {
    return std::all_of(first, last, [](uint8_t byte) { return byte == 0; });
  }
  std::array<uint8_t, native_bytes> native{};
  unsigned offset = 0;
  uint16_t mask = 0;
  uint8_t wire_sequence = 0;
};
