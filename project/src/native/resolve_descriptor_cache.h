// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>

namespace p2::native {

template <typename View, typename Set, std::size_t Capacity>
class ResolveDescriptorCache {
 public:
  enum class Usage { Fallback, Allocated, Rebound, Hit };
  struct Result { Set set{}; Usage usage = Usage::Fallback; };

  template <typename Allocate>
  Result Acquire(View source, View destination, Allocate allocate) {
    if (!enabled_) return {};
    for (std::size_t i = 0; i < used_; ++i) {
      const auto& entry = entries_[i];
      if (entry.source == source && entry.destination == destination) {
        return {entry.set, Usage::Hit};
      }
    }
    if (used_ == Capacity) return {};
    auto& entry = entries_[used_];
    const bool rebound = entry.set != Set{};
    if (!rebound) {
      entry.set = allocate();
      if (!entry.set) {
        Disable();
        return {};
      }
    }
    entry.source = source;
    entry.destination = destination;
    ++used_;
    return {entry.set, rebound ? Usage::Rebound : Usage::Allocated};
  }

  // The caller must establish GPU completion and reset the command buffers.
  void Rewind() { used_ = 0; }
  void Disable() { enabled_ = false; }

 private:
  struct Entry { View source{}; View destination{}; Set set{}; };
  std::array<Entry, Capacity> entries_{};
  std::size_t used_ = 0;
  bool enabled_ = true;
};

}  // namespace p2::native
