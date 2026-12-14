#ifndef KOMORI_SHOGI_SPLITTED_HAND_HPP_
#define KOMORI_SHOGI_SPLITTED_HAND_HPP_

#include <algorithm>
#include <array>
#include <cstdint>

#include "komori/shogi/typedefs.hpp"

namespace komori {
// コンストラクタのループで全駒種を設定し、ループ展開対象の事前初期化と境界検査を避ける。
// NOLINTBEGIN(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-type-member-init)
/// 駒種ごとに別スロットで持駒を管理し、和集合・積集合（max/min）を高速に行うクラス。
class SplittedHand {
 public:
  explicit SplittedHand(Hand hand) {
    for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
      val_[pr] = hand & PIECE_BIT_MASK2[pr];
    }
  }

  static SplittedHand Zero() { return SplittedHand{HAND_ZERO}; }

  static SplittedHand Full() { return SplittedHand{static_cast<Hand>(HAND_BIT_MASK)}; }

  explicit operator Hand() const { return ToHand(); }
  Hand ToHand() const {
    InternalType hand = HAND_ZERO;
    KOMORI_UNROLL(PIECE_HAND_NB - 1) for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
      hand |= val_[pr];
    }
    return static_cast<Hand>(hand);
  }

  void MergeByMax(const Hand& other) {
    KOMORI_UNROLL(PIECE_HAND_NB - 1) for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
      val_[pr] = std::max<InternalType>(val_[pr], other & PIECE_BIT_MASK2[pr]);
    }
  }

  void MergeByMin(const Hand& other) {
    KOMORI_UNROLL(PIECE_HAND_NB - 1) for (PieceType pr = PIECE_HAND_ZERO; pr < PIECE_HAND_NB; ++pr) {
      val_[pr] = std::min<InternalType>(val_[pr], other & PIECE_BIT_MASK2[pr]);
    }
  }

 private:
  using InternalType = std::uint_fast32_t;

  std::array<InternalType, PIECE_HAND_NB> val_;
};
// NOLINTEND(cppcoreguidelines-pro-bounds-constant-array-index,cppcoreguidelines-pro-type-member-init)
}  // namespace komori

#endif  // KOMORI_SHOGI_SPLITTED_HAND_HPP_
