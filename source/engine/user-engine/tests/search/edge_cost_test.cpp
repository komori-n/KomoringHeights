#include "komori/search/expansion/edge_cost.hpp"

#include <limits>

#include <gtest/gtest.h>

#include "komori/search/params/evaluation_parameters.hpp"
#include "komori/shogi/move_picker.hpp"
#include "test_lib.hpp"

namespace komori::search {
TEST(EdgeCostTest, WeightFollowsSmoothedMateRatio) {
  // 決着が無い間は事前の 10% だけなので重みは 0。
  EXPECT_EQ(detail::EdgeCostWeight({}), 0);
  EXPECT_EQ(detail::EdgeCostWeight({0, 100, 0}), 0);
  // (50 * 1000 + 3200) / 132 = 403 は 250〜450 の間なので、4 * 153 / 200 = 3。
  EXPECT_EQ(detail::EdgeCostWeight({50, 50, 0}), 3);
  EXPECT_EQ(detail::EdgeCostWeight({100, 0, 0}), detail::kEdgeCostWeight);
}

TEST(EdgeCostTest, CheckEdgeCostScalesCheckHeuristic) {
  const auto saved = detail::tl_dfpn_plus_parameters;
  detail::tl_dfpn_plus_parameters = detail::kDefaultDfpnPlusParameters;
  EXPECT_EQ(detail::CheckEdgeCost(0, 4), 0);
  EXPECT_EQ(detail::CheckEdgeCost(2 * kPnDnUnit, 4), kPnDnUnit);
  EXPECT_EQ(detail::CheckEdgeCost(2 * kPnDnUnit, 0), 0);

  // 基礎値の 1 単位からのずれは経験則の側に数え、1 単位を下回る分は 0 に切り上げる。
  detail::tl_dfpn_plus_parameters.or_pn_base = kPnDnUnit + kPnDnStep;
  EXPECT_EQ(detail::CheckEdgeCost(0, 4), kPnDnStep / 2);
  detail::tl_dfpn_plus_parameters.or_pn_base = kPnDnUnit - kPnDnStep;
  EXPECT_EQ(detail::CheckEdgeCost(kPnDnStep, 4), 0);
  detail::tl_dfpn_plus_parameters = saved;
}

TEST(EdgeCostTest, CheckHeuristicMatchesInitialPnDn) {
  ASSERT_TRUE(LoadEvaluationParametersFromFile(""));
  InitEvaluationParameters(0);
  TestNode n{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};
  for (const auto& move : MovePicker{*n}) {
    const auto heuristic = detail::OrCheckHeuristic(n->Pos(), move.move, nullptr);
    EXPECT_EQ(detail::OrInitialPnDn(heuristic), InitialPnDn(*n, move.move));
    const PnDn initial_pn = InitialPnDn(*n, move.move).first;
    EXPECT_EQ(detail::CheckEdgeCost(heuristic.pn, 4), initial_pn > kPnDnUnit ? (initial_pn - kPnDnUnit) / 2 : 0);
  }
}

TEST(EdgeCostTest, SaturatesEdgeCostToStoredWidth) {
  EXPECT_EQ(detail::SaturateEdgeCost(10), 10);
  EXPECT_EQ(detail::SaturateEdgeCost(kInfinitePnDn), std::numeric_limits<detail::EdgeCostValue>::max());
}

TEST(EdgeCostTest, ScopeEnablesEdgeCostOnlyWhileAlive) {
  // 手順構築の探索は scope の外で走るので、既定では辺のコストを使わない。
  EXPECT_FALSE(detail::tl_edge_cost_enabled);
  {
    const EdgeCostScope outer;
    EXPECT_TRUE(detail::tl_edge_cost_enabled);
    {
      const EdgeCostScope inner;
      EXPECT_TRUE(detail::tl_edge_cost_enabled);
    }
    EXPECT_TRUE(detail::tl_edge_cost_enabled);
  }
  EXPECT_FALSE(detail::tl_edge_cost_enabled);
}
}  // namespace komori::search
