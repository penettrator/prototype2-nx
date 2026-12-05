// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <optional>

namespace p2::native {

enum class FencePollStatus { Complete, Pending, Error };

// The caller supplies only successfully submitted fences of one Vulkan queue,
// in signal operation order. GPU progress during this search can leave newly
// completed submissions for the next poll, but cannot extend the proven prefix.
template <typename Probe>
std::optional<std::size_t> CompletedFencePrefix(std::size_t count, Probe probe) {
  std::size_t first = 0;
  std::size_t last = count;
  while (first < last) {
    const std::size_t middle = first + (last - first) / 2;
    switch (probe(middle)) {
      case FencePollStatus::Complete:
        first = middle + 1;
        break;
      case FencePollStatus::Pending:
        last = middle;
        break;
      case FencePollStatus::Error:
        return std::nullopt;
    }
  }
  return first;
}

}  // namespace p2::native
