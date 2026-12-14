#include <limits>

#include <gtest/gtest.h>

#include "komori/search/pv/budget/work_budget.hpp"

namespace komori::search {
namespace {
constexpr std::uint64_t kProofBytes = PvWorkBudget::Default(PvLimit::kProofBytes);
class PvCertifiedRepairBudgetTest : public ::testing::Test {};

TEST_F(PvCertifiedRepairBudgetTest, DefaultOnUsesWorkBudgetCapacity) {
  EXPECT_TRUE(PvWorkBudget::Requested());
  EXPECT_TRUE(PvWorkBudget::NormalEnabled());
  EXPECT_EQ(PvWorkBudget::ReadCapacity(), 2097152U);
}

TEST_F(PvCertifiedRepairBudgetTest, ExplicitOffDisablesRepairAndFreezesTheSession) {
  const PvWorkBudget::Settings off{false};
  {
    const PvWorkBudget::SessionScope scope{off};
    EXPECT_FALSE(scope.Get().requested);
    EXPECT_FALSE(PvWorkBudget::Requested());
    EXPECT_FALSE(PvWorkBudget::SessionSettings().requested);
    EXPECT_FALSE(PvWorkBudget::NormalEnabled());
    EXPECT_EQ(PvWorkBudget::ReadCapacity(), 16384U);
  }
  EXPECT_TRUE(PvWorkBudget::Requested());
  EXPECT_TRUE(PvWorkBudget::NormalEnabled());
}

TEST_F(PvCertifiedRepairBudgetTest, SettingsDefaultToOnOutsideScope) {
  const PvWorkBudget::Settings defaults;
  EXPECT_TRUE(defaults.requested);
  EXPECT_TRUE(PvWorkBudget::SessionSettings().requested);
}

TEST_F(PvCertifiedRepairBudgetTest, NormalBudgetsComeFromTheWorkBudgetTable) {
  EXPECT_TRUE(PvWorkBudget::NormalEnabled());
  EXPECT_EQ(PvWorkBudget::ReadCapacity(), PvWorkBudget::Default(PvLimit::kProofNodes));
  EXPECT_EQ(PvWorkBudget::ProofBytes(), PvWorkBudget::Default(PvLimit::kProofBytes));
}

TEST_F(PvCertifiedRepairBudgetTest, NestedSessionRestoresOuterSettings) {
  {
    const PvWorkBudget::SessionScope outer{{true}};
    EXPECT_TRUE(outer.Get().requested);
    EXPECT_TRUE(PvWorkBudget::SessionSettings().requested);
    EXPECT_TRUE(PvWorkBudget::NormalEnabled());
    {
      const PvWorkBudget::SessionScope inner{{false}};
      EXPECT_FALSE(inner.Get().requested);
      EXPECT_FALSE(PvWorkBudget::NormalEnabled());
    }
    EXPECT_TRUE(PvWorkBudget::NormalEnabled());
  }
  EXPECT_TRUE(PvWorkBudget::NormalEnabled());
}

TEST_F(PvCertifiedRepairBudgetTest, ActualHorizonFollowsReaderAndRemainingBoardDepth) {
  EXPECT_EQ(PvWorkBudget::ActualHorizon(1), kPvProofReadDepthLimit - 1);
  EXPECT_EQ(PvWorkBudget::ActualHorizon(kMaxDepthFromRoot - 10), 9U);
  EXPECT_EQ(PvWorkBudget::ActualHorizon(kMaxDepthFromRoot - 1), 0U);
  EXPECT_EQ(PvWorkBudget::ActualHorizon(-1), 0U);
}
TEST_F(PvCertifiedRepairBudgetTest, ParentAndProbeNodesShareTheCumulativeBoundaryWithoutOverflow) {
  constexpr std::uint64_t limit = 6000000;
  constexpr std::uint64_t reserve = kMaxMovesPerNode + 1;
  std::uint64_t spent = limit - reserve - 3;
  EXPECT_TRUE(PvWorkBudget::HasNodeRoom(spent, 2, limit));
  spent += 2;  // 親再認証終了時の加算後、次の取得へ残量を引き継ぐ。
  EXPECT_TRUE(PvWorkBudget::HasNodeRoom(spent, 0, limit));
  EXPECT_FALSE(PvWorkBudget::HasNodeRoom(spent, 1, limit));
  EXPECT_FALSE(PvWorkBudget::HasNodeRoom(limit, 0, limit));
  EXPECT_FALSE(PvWorkBudget::HasNodeRoom(limit + 1, 0, limit));
  EXPECT_FALSE(PvWorkBudget::HasNodeRoom(0, 0, reserve));
  EXPECT_FALSE(PvWorkBudget::HasNodeRoom(0, std::numeric_limits<std::uint64_t>::max(), limit));
  EXPECT_FALSE(PvWorkBudget::HasNodeRoom(std::numeric_limits<std::uint64_t>::max(), 1, limit));
}

TEST_F(PvCertifiedRepairBudgetTest, ChildWorkLeavesFiniteReservationForParentCertificate) {
  const auto limit = PvWorkBudget::ProofBytes();
  const auto reserve = limit / 4;
  const auto spent = limit - reserve;
  EXPECT_EQ(PvWorkBudget::ProofCapacity(20, spent, 100, kPvProofReadDepthLimit, reserve), 0U);
  EXPECT_EQ(PvWorkBudget::ProofCapacity(20, spent, 100), 100U);
  EXPECT_EQ(PvWorkBudget::ProofCapacity(20, limit + 1, 100, kPvProofReadDepthLimit, reserve), 0U);
}

TEST_F(PvCertifiedRepairBudgetTest, ExhaustedByteReservationSaturatesWithoutUnsignedWrap) {
  const auto unit = PvWorkBudget::kBytesPerActualNode;
  EXPECT_EQ(PvWorkBudget::ProofCapacity(20, kProofBytes, 100), 0U);
  EXPECT_EQ(PvWorkBudget::ProofCapacity(20, kProofBytes + 1, 100), 0U);
  EXPECT_EQ(PvWorkBudget::ProofCapacity(20, kProofBytes - unit, 100), 1U);
  EXPECT_EQ(PvWorkBudget::ProofCapacity(20, 0, 100), 100U);
}

}  // namespace
}  // namespace komori::search
