#ifndef KOMORI_SEARCH_PV_TYPES_WITNESS_CONTEXT_HPP_
#define KOMORI_SEARCH_PV_TYPES_WITNESS_CONTEXT_HPP_

#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>

#include "komori/shogi/typedefs.hpp"

namespace komori::search {

/// witnessの固定局面。各項目は探索局面と同じ型で保持する。
struct PvWitnessContext {
  Key board_key{};
  Key path_key{};
  Hand or_hand{HAND_ZERO};
  Hand and_hand{HAND_ZERO};
  Depth depth{};
  NodeType type{NodeType::kAndNode};

  /// 旧6要素配列と同じ符号なし表現。paddingは参照しない。
  constexpr std::array<std::uint64_t, 6> ToArray() const noexcept {
    return {board_key,
            path_key,
            static_cast<std::uint64_t>(or_hand),
            static_cast<std::uint64_t>(and_hand),
            static_cast<std::uint64_t>(depth),
            static_cast<std::uint64_t>(type)};
  }

  constexpr std::uint64_t operator[](std::size_t index) const noexcept {
    assert(index < 6);
    return ToArray()[index];
  }

  friend constexpr bool operator==(const PvWitnessContext& lhs, const PvWitnessContext& rhs) noexcept {
    return lhs.board_key == rhs.board_key && lhs.path_key == rhs.path_key && lhs.or_hand == rhs.or_hand &&
           lhs.and_hand == rhs.and_hand && lhs.depth == rhs.depth && lhs.type == rhs.type;
  }

  friend constexpr bool operator!=(const PvWitnessContext& lhs, const PvWitnessContext& rhs) noexcept {
    return !(lhs == rhs);
  }

  friend bool operator<(const PvWitnessContext& lhs, const PvWitnessContext& rhs) noexcept {
    // 深さも符号なしに変換し、旧配列の辞書順を保つ。
    return lhs.ToArray() < rhs.ToArray();
  }
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_PV_TYPES_WITNESS_CONTEXT_HPP_
