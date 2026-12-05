// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace p2::native {

// Visit contiguous enabled register runs in ascending bitmap/register order.
// Each bitmap word covers 64 float registers; a guest float register is 4 uint32_t words.
template <typename Callback>
void ForEachFloatConstantRun(const uint64_t* bitmap, Callback&& callback) {
  for (uint32_t word = 0; word < 4; ++word) {
    uint64_t bits = bitmap[word];
    while (bits) {
      const uint32_t first = std::countr_zero(bits);
      const uint64_t shifted = bits >> first;
      const uint32_t count = std::countr_one(shifted);
      callback(word * 64 + first, count);
      const uint64_t run = count == 64 ? UINT64_MAX : ((uint64_t(1) << count) - 1);
      bits &= ~(run << first);
    }
  }
}

inline size_t CopyFloatConstantRuns(uint8_t* out, const uint32_t* register_words,
                                    const uint64_t* bitmap) {
  size_t written = 0;
  ForEachFloatConstantRun(bitmap, [&](uint32_t first, uint32_t count) {
#if defined(__aarch64__)
    const uint32_t* src = register_words + size_t(first) * 4;
    uint8_t* dst = out + written;
    uint32_t rem = count;
    while (rem >= 4) {
      const uint32x4_t v0 = vld1q_u32(src);
      const uint32x4_t v1 = vld1q_u32(src + 4);
      const uint32x4_t v2 = vld1q_u32(src + 8);
      const uint32x4_t v3 = vld1q_u32(src + 12);
      vst1q_u8(dst, vreinterpretq_u8_u32(v0));
      vst1q_u8(dst + 16, vreinterpretq_u8_u32(v1));
      vst1q_u8(dst + 32, vreinterpretq_u8_u32(v2));
      vst1q_u8(dst + 48, vreinterpretq_u8_u32(v3));
      src += 16;
      dst += 64;
      rem -= 4;
    }
    while (rem--) {
      vst1q_u8(dst, vreinterpretq_u8_u32(vld1q_u32(src)));
      src += 4;
      dst += 16;
    }
    written += size_t(count) * 4 * sizeof(uint32_t);
#else
    if (count < 4) {
      for (uint32_t i = 0; i < count; ++i) {
        std::memcpy(out + written, register_words + size_t(first + i) * 4,
                    4 * sizeof(uint32_t));
        written += 4 * sizeof(uint32_t);
      }
    } else {
      const size_t bytes = size_t(count) * 4 * sizeof(uint32_t);
      std::memcpy(out + written, register_words + size_t(first) * 4, bytes);
      written += bytes;
    }
#endif
  });
  return written;
}

}  // namespace p2::native
