#ifndef KOMORI_SEARCH_EXPANSION_MOVE_RESULT_COMPARER_HPP_
#define KOMORI_SEARCH_EXPANSION_MOVE_RESULT_COMPARER_HPP_

#include <cassert>

#include "komori/common/pv_candidate_order.hpp"
#include "komori/shogi/hands.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"

namespace komori::search {

struct MoveResult {
  // 比較処理中だけ有効な探索結果を参照する非所有view。
  const tt::SearchResult& result;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
  ExtMove move;
  PieceType captured_piece;
};

inline PieceType CapturedPieceType(const Node& n, Move move) {
  return raw_type_of(n.Pos().piece_on(to_sq(move)));
}

inline MoveResult MakeMoveResult(const Node& n, const tt::SearchResult& result, ExtMove move) {
  return {result, move, CapturedPieceType(n, move.move)};
}

class MoveResultComparer {
 public:
  MoveResultComparer() = default;
  MoveResultComparer(Hand parent_or_hand, NodeType node_type)
      : parent_or_hand_{parent_or_hand}, node_type_{node_type} {}

  /// 詰み・不詰の付随データを使わずに決まる順序。負なら `lhs` が先、0 なら `operator()` で比較する。
  int CompareWithoutFinalData(const tt::SearchResult& lhs,
                              int lhs_value,
                              const tt::SearchResult& rhs,
                              int rhs_value) const {
    const auto lhs_phi = lhs.Phi(node_type_);
    const auto rhs_phi = rhs.Phi(node_type_);
    if (lhs_phi != rhs_phi) {
      return lhs_phi < rhs_phi ? -1 : 1;
    }
    const auto lhs_delta = lhs.Delta(node_type_);
    const auto rhs_delta = rhs.Delta(node_type_);
    if (lhs_delta != rhs_delta) {
      return lhs_delta < rhs_delta ? -1 : 1;
    }
    if (lhs.IsFinal()) {
      return 0;
    }

    // φ・δが等しいため、lhsが未確定ならrhsも未確定である。
    const auto lhs_searched_len = lhs.GetUnknownData().searched_len;
    const auto rhs_searched_len = rhs.GetUnknownData().searched_len;
    if (lhs_searched_len != rhs_searched_len) {
      return lhs_searched_len < rhs_searched_len ? -1 : 1;
    }
    if (lhs_value != rhs_value) {
      return lhs_value < rhs_value ? -1 : 1;
    }
    return 0;
  }

  bool operator()(const MoveResult& lhs, const MoveResult& rhs) const {
    if (const auto order = CompareWithoutFinalData(lhs.result, lhs.move.value, rhs.result, rhs.move.value);
        order != 0) {
      return order < 0;
    }

    if (lhs.result.Pn() == 0) {
      const auto lhs_len = lhs.result.GetProvenData().len;
      const auto rhs_len = rhs.result.GetProvenData().len;
      const auto order = ComparePvCandidate(node_type_ == NodeType::kOrNode ? PvSide::kAttacker : PvSide::kDefender,
                                            lhs_len, CalcEffectiveUnused(lhs), rhs_len, CalcEffectiveUnused(rhs));
      if (order != PvOrder::kEqual) {
        return order == PvOrder::kLhsBetter;
      }
    }

    if (lhs.result.Dn() == 0) {
      const auto lhs_repetition_start = lhs.result.GetDisprovenData().repetition_start;
      const auto rhs_repetition_start = rhs.result.GetDisprovenData().repetition_start;
      if (lhs_repetition_start != rhs_repetition_start) {
        return (node_type_ == NodeType::kAndNode) ^ (lhs_repetition_start < rhs_repetition_start);
      }
    }

    return lhs.move.value < rhs.move.value;
  }

 private:
  PieceCount CalcEffectiveUnused(const MoveResult& move_result) const {
    assert(move_result.result.Pn() == 0);
    const auto& data = move_result.result.GetProvenData();
    if (node_type_ == NodeType::kOrNode) {
      const Hand proof_hand = BeforeHand(move_result.move.move, move_result.captured_piece, data.proof_hand);
      PieceCount unused = data.unused;
      if (move_result.captured_piece != NO_PIECE_TYPE && data.proof_hand == proof_hand) {
        ++unused;
      }
      return static_cast<PieceCount>(unused + ExtraHandCount(parent_or_hand_, proof_hand));
    }

    return static_cast<PieceCount>(data.unused + ExtraHandCount(parent_or_hand_, data.proof_hand));
  }

  Hand parent_or_hand_{};
  NodeType node_type_{NodeType::kOrNode};
};

}  // namespace komori::search

#endif  // KOMORI_SEARCH_EXPANSION_MOVE_RESULT_COMPARER_HPP_
