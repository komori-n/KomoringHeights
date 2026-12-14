#ifndef KOMORI_SHOGI_OBVIOUS_FINAL_HPP_
#define KOMORI_SHOGI_OBVIOUS_FINAL_HPP_

#include <optional>

#include "komori/shogi/hands.hpp"
#include "komori/shogi/moves.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori {
struct ObviousFinalResult {
  Hand disproof_hand{kInvalidHand};
  Hand proof_hand{kInvalidHand};
  PieceCount unused{0};
};

inline std::optional<ObviousFinalResult> CheckObviousFinalAfter(const Node& n,
                                                                Move move,
                                                                LookupMode expansion_strategy) {
  // 公開上はconstの局面をRAIIで一時更新し、スコープ終了時に必ず復元する。
  // 判定は局面だけを読むので、Node の手順・経路ハッシュ・千日手履歴は更新せず Position だけを進める。
  Position& pos = const_cast<Position&>(n.Pos());  // NOLINT(cppcoreguidelines-pro-type-const-cast)
  StateInfo st;  // NOLINT(cppcoreguidelines-pro-type-member-init): do_move() が読む前に全フィールドを書く
  pos.do_move(move, st);
  const auto undo_defer = Defer([&pos, move] { pos.undo_move(move); });
  if (!DoesHaveMatePossibility(pos)) {
    const Hand curr_hand = static_cast<Hand>(HAND_BIT_MASK);
    const Hand hand = RemoveIfHandGivesOtherChecks(pos, curr_hand);
    return ObviousFinalResult{hand, kInvalidHand, 0};
  }
  if (auto [best_move, proof_hand] = CheckMate1Ply(pos); proof_hand != kInvalidHand) {
    PieceCount unused = OnePlyMateUnused(n.Pos(), best_move);
    if (expansion_strategy == LookupMode::kExactLen) {
      unused += Count(n.OrHand() - proof_hand);
      proof_hand = n.OrHand();
    }
    return ObviousFinalResult{kInvalidHand, proof_hand, unused};
  }

  return std::nullopt;
}

}  // namespace komori

#endif  // KOMORI_SHOGI_OBVIOUS_FINAL_HPP_
