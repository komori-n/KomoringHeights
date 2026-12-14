#ifndef KOMORI_TESTS_SEARCH_PV_WITNESS_CONTEXT_TEST_HELPER_HPP_
#define KOMORI_TESTS_SEARCH_PV_WITNESS_CONTEXT_TEST_HELPER_HPP_

#include <cassert>
#include <cstddef>
#include <cstdint>

#include "komori/search/pv/types/witness_context.hpp"

namespace komori::search {

/// 各項目の不一致を作る。node種別も有効値の範囲で反転する。
inline void FlipPvWitnessContextFieldForTest(PvWitnessContext& context, std::size_t field) {
  assert(field < 6);
  switch (field) {
    case 0:
      context.board_key ^= 1;
      break;
    case 1:
      context.path_key ^= 1;
      break;
    case 2:
      context.or_hand = Hand{static_cast<std::uint32_t>(context.or_hand) ^ 1U};
      break;
    case 3:
      context.and_hand = Hand{static_cast<std::uint32_t>(context.and_hand) ^ 1U};
      break;
    case 4:
      context.depth ^= 1;
      break;
    case 5:
      context.type = ~context.type;
      break;
  }
}

}  // namespace komori::search

#endif  // KOMORI_TESTS_SEARCH_PV_WITNESS_CONTEXT_TEST_HELPER_HPP_
