#ifndef KOMORI_SHOGI_MOVES_HPP_
#define KOMORI_SHOGI_MOVES_HPP_

#include <optional>
#include <utility>

#include <mate/mate.h>

#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"

namespace komori {

/// AND局面で王手を掛けている駒が 1 枚だけならその升を返し、両王手等なら `std::nullopt` を返す。
inline std::optional<Square> TryGetCheckerSquare(const Node& n) {
  Bitboard checkers = n.Pos().checkers();
  if (checkers.pop_count() == 1) {
    return {checkers.pop()};
  }
  return std::nullopt;
}

/// AND局面 `n` で `move` が合駒かどうかを判定する。
inline bool IsInterposition(const Node& n, Move move) {
  const auto checker_sq = TryGetCheckerSquare(n);
  if (!checker_sq) {
    // 両王手は合駒しようがない
    return false;
  }
  const Square king_sq = n.AndKingSquare();

  return between_bb(king_sq, *checker_sq).test(to_sq(move));
}

/// 同じ移動元・移動先の成・不成の組で、`lhs` が成、`rhs` が不成なら true を返す。
inline bool IsPromotionOverNonPromotion(Move lhs, Move rhs) {
  return !is_drop(lhs) && !is_drop(rhs) && from_sq(lhs) == from_sq(rhs) && to_sq(lhs) == to_sq(rhs) &&
         is_promote(lhs) && !is_promote(rhs);
}

/// 手の最終 tie-break。同じ移動元・移動先の成・不成の組なら成を優先し、それ以外は手の値の昇順で決める。
inline bool PreferMoveTieBreak(Move lhs, Move rhs) {
  if (IsPromotionOverNonPromotion(lhs, rhs)) {
    return true;
  }
  if (IsPromotionOverNonPromotion(rhs, lhs)) {
    return false;
  }
  return lhs < rhs;
}

inline Hand OnePlyMateProofHand(Move move) {
  Hand hand = HAND_ZERO;
  if (is_drop(move)) {
    add_hand(hand, move_dropped_piece(move));
  }
  return hand;
}

inline PieceCount OnePlyMateUnused(const Position& pos, Move move) {
  return pos.capture(move) ? 1 : 0;
}

/// OR局面 `pos` の 1 手詰を判定し、なければ `{MOVE_NONE, kInvalidHand}` を返す。
/// 自玉に王手がかかっている等、一部局面では 1 手詰を見つけられない。
inline std::pair<Move, Hand> CheckMate1Ply(const Position& pos) {
  if (!pos.in_check()) {
    if (auto move = Mate::mate_1ply(pos); move != MOVE_NONE) {
      // mate_1ply が返してくる手は必ず近接王手なので、HandSet{ProofHandTag{}} で証明駒を計算する必要はない
      return {move, OnePlyMateProofHand(move)};
    }
  }
  return {MOVE_NONE, kInvalidHand};
}

}  // namespace komori

#endif  // KOMORI_SHOGI_MOVES_HPP_
