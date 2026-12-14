#include "komori/shogi/splitted_hand.hpp"

#include <gtest/gtest.h>

#include "test_lib.hpp"

namespace komori {
TEST(HandsTest, SplittedHandMergeByMax) {
  komori::SplittedHand hand = komori::SplittedHand::Zero();
  const Hand rhs = MakeHand<PAWN, LANCE, LANCE, SILVER, GOLD, BISHOP, ROOK>();

  hand.MergeByMax(rhs);
  EXPECT_EQ(hand.ToHand(), rhs);
}

TEST(HandsTest, SplittedHandMergeByMin) {
  komori::SplittedHand hand = komori::SplittedHand::Full();
  const Hand rhs = MakeHand<PAWN, LANCE, LANCE, SILVER, GOLD, BISHOP, ROOK>();

  hand.MergeByMin(rhs);
  EXPECT_EQ(hand.ToHand(), rhs);
}

TEST(HandsTest, SplittedHandZero) {
  const SplittedHand hand = SplittedHand::Zero();

  EXPECT_EQ(hand.ToHand(), HAND_ZERO);
}

TEST(HandsTest, SplittedHandFull) {
  const SplittedHand hand = SplittedHand::Full();

  EXPECT_EQ(hand.ToHand(), static_cast<Hand>(HAND_BIT_MASK));
}
}  // namespace komori
