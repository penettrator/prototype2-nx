// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <bit>
#include <cstdint>
#include <cstring>

namespace p2::native {
inline constexpr uint32_t kFetchSlotWords = 6;
inline constexpr uint32_t kFetchSlots = 32;
inline constexpr uint32_t kFetchSnapshotBytes = kFetchSlots * kFetchSlotWords * sizeof(uint32_t);

// Every slot outside dirty_slots already matches the last upload. Keep the
// bulk copy for dense changes, where many small copies cost more work.
inline uint32_t CopyFetchSnapshot(uint32_t* snapshot, const uint32_t* words,
                                  uint32_t dirty_slots, bool sparse) {
  if (!sparse || std::popcount(dirty_slots) > 8) {
    std::memcpy(snapshot, words, kFetchSnapshotBytes);
    return kFetchSnapshotBytes;
  }
  uint32_t slots = 0;
  while (dirty_slots) {
    const uint32_t offset = std::countr_zero(dirty_slots) * kFetchSlotWords;
    std::memcpy(snapshot + offset, words + offset, kFetchSlotWords * sizeof(uint32_t));
    dirty_slots &= dirty_slots - 1;
    ++slots;
  }
  return slots * kFetchSlotWords * sizeof(uint32_t);
}

inline bool FetchSnapshotEqual(const uint32_t* a, const uint32_t* b,
                               uint32_t dirty_mask, bool sparse) {
  if (!dirty_mask) return true;
  if (!sparse || std::popcount(dirty_mask) > 8) {
    return std::memcmp(a, b, kFetchSnapshotBytes) == 0;
  }
  uint32_t remaining = dirty_mask;
  while (remaining) {
    const uint32_t slot = uint32_t(std::countr_zero(remaining));
    remaining &= remaining - 1;
    if (std::memcmp(a + slot * kFetchSlotWords, b + slot * kFetchSlotWords,
                    kFetchSlotWords * sizeof(uint32_t)) != 0) {
      return false;
    }
  }
  return true;
}
}  // namespace p2::native
