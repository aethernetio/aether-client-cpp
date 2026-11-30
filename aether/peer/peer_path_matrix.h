// Copyright 2026 Aethernet Inc. Licensed under the Apache License, Version 2.0.
#ifndef AETHER_PEER_PEER_PATH_MATRIX_H_
#define AETHER_PEER_PEER_PATH_MATRIX_H_

#include <cstddef>
#include <utility>

namespace ae::peer_path_matrix_internal {
// A diagonal traversal covers both endpoints early and visits every pair
// exactly once in first_count * second_count steps. Both counts are nonzero.
constexpr std::pair<std::size_t, std::size_t> PairAt(std::size_t first_count,
                                                     std::size_t second_count,
                                                     std::size_t slot) {
  auto const first = slot % first_count;
  return {first, (slot / first_count + first) % second_count};
}
template <typename Visitor>
void VisitBatch(std::size_t first_count, std::size_t second_count,
                std::size_t& next, std::size_t limit, Visitor&& accept) {
  auto const total = first_count * second_count;
  for (std::size_t seen = 0; seen < total && limit; ++seen) {
    auto const current = next % total;
    next = (current + 1) % total;
    auto [first, second] = PairAt(first_count, second_count, current);
    if (accept(first, second)) {
      --limit;
    }
  }
}
}  // namespace ae::peer_path_matrix_internal
#endif  // AETHER_PEER_PEER_PATH_MATRIX_H_
