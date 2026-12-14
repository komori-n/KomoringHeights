#include "komori/common/pv_candidate_order.hpp"

#include <gtest/gtest.h>

namespace komori {
TEST(PvCandidateOrder, AttackerPrefersShorterThenLessUnused) {
  EXPECT_EQ(ComparePvCandidate(PvSide::kAttacker, 3, 5, 5, 0), PvOrder::kLhsBetter);
  EXPECT_EQ(ComparePvCandidate(PvSide::kAttacker, 5, 0, 3, 5), PvOrder::kRhsBetter);
  EXPECT_EQ(ComparePvCandidate(PvSide::kAttacker, 5, 1, 5, 2), PvOrder::kLhsBetter);
  EXPECT_EQ(ComparePvCandidate(PvSide::kAttacker, 5, 2, 5, 1), PvOrder::kRhsBetter);
  EXPECT_EQ(ComparePvCandidate(PvSide::kAttacker, 5, 2, 5, 2), PvOrder::kEqual);
}

TEST(PvCandidateOrder, DefenderPrefersLongerThenLessUnused) {
  EXPECT_EQ(ComparePvCandidate(PvSide::kDefender, 5, 5, 3, 0), PvOrder::kLhsBetter);
  EXPECT_EQ(ComparePvCandidate(PvSide::kDefender, 3, 0, 5, 5), PvOrder::kRhsBetter);
  EXPECT_EQ(ComparePvCandidate(PvSide::kDefender, 5, 1, 5, 2), PvOrder::kLhsBetter);
  EXPECT_EQ(ComparePvCandidate(PvSide::kDefender, 5, 2, 5, 1), PvOrder::kRhsBetter);
  EXPECT_EQ(ComparePvCandidate(PvSide::kDefender, 5, 2, 5, 2), PvOrder::kEqual);
}
}  // namespace komori
