#include <algorithm>
#include <atomic>
#include <limits>
#include <vector>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

constexpr const char* kMateInNine = "7k1/9/8R/9/9/9/9/9/K8 b B 1";

class SettledRootMoveTest : public testing::Test {
 protected:
  SettledRootMoveTest()
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, 1, false} {
    tt_.Resize(16);
  }

  MateLen ProveAndStore(::TestNode& n) {
    n.Pos().set_nodes(&nodes_);
    core_.PushExpansion(*n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto proof = core_.IterativeDeepeningSearch(*n, {});
    core_.PopExpansion();
    EXPECT_EQ(proof.Pn(), 0U);
    tt_.Store(*n, proof);
    return proof.GetProvenData().len;
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

// 改善反復の最後の段で手順が変わらずに終えた構築は、収束したと書く。
TEST_F(SettledRootMoveTest, WritesSettledWhenLastIterationKeepsLine) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  bool settled = false;
  PvConstructionOutputs outputs{};
  outputs.refinement_settled = &settled;

  const auto pv = core_.ConstructPv(*n, PvConstructionRequest{len}, outputs);

  ASSERT_TRUE(pv.has_value());
  EXPECT_EQ(pv->size(), 9U);
  EXPECT_TRUE(settled);
}

// 停止した構築は、反復を残したかもしれないので収束としない。
TEST_F(SettledRootMoveTest, DoesNotWriteSettledWhenStopped) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  bool settled = true;
  PvConstructionOutputs outputs{};
  outputs.refinement_settled = &settled;
  stop_ = true;

  (void)core_.ConstructPv(*n, PvConstructionRequest{len}, outputs);

  EXPECT_FALSE(settled);
}

// 根の改善で収束した根の手を渡しても、その手の手順を有効なまま返す。
TEST_F(SettledRootMoveTest, RootImprovementKeepsValidLineOfSettledMove) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  const auto first = core_.ConstructPv(*n, PvConstructionRequest{len});
  ASSERT_TRUE(first.has_value());
  const std::vector<Move> baseline(first->begin(), first->end());
  const auto validator = [&n](const MovesFromRoot& pv) { return ValidatePvSuffix(*n, pv, nullptr); };
  PvConstructionRequest request{MateLen{static_cast<std::uint32_t>(baseline.size())}, validator};
  request.root_baseline = &baseline;
  request.settled_root_move = baseline.front();

  const auto pv = core_.ConstructPv(*n, request);

  ASSERT_TRUE(pv.has_value());
  EXPECT_EQ(pv->size(), baseline.size());
  EXPECT_EQ(pv->front(), baseline.front());
  EXPECT_TRUE(validator(*pv));
  EXPECT_TRUE(IsStrictPvTerminal(*n, *pv));
}

// 検証済みの手順を返して終わった構築は、反復が決めた出口を持つ。止まった原因は出口と別の欄に出る。
TEST_F(SettledRootMoveTest, ExitKeepsIterationReasonWhenPvNodeBudgetIsHit) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  const auto validator = [&n](const MovesFromRoot& pv) { return ValidatePvSuffix(*n, pv, nullptr); };
  // 予算を 1/8 ずつ増やすと、最終化の段で終わる構築と、予算に当たったまま検証済みの手順を採用する構築が現れる。
  bool finalization_without_stop = false;
  bool budget_hit_with_line = false;
  for (std::uint64_t budget = 1; budget <= (1U << 16); budget += std::max<std::uint64_t>(1, budget / 8)) {
    PvWorkBudget::Scope work{monitor_.NodeCount()};
    work.Settings().Default(PvLimit::kPvNodes, budget);
    const auto pv = core_.ConstructPv(*n, PvConstructionRequest{len, validator});
    const auto& quality = core_.LastPvQuality();
    if (!pv) {
      continue;
    }
    EXPECT_NE(quality.exit, "stop") << "budget=" << budget;
    finalization_without_stop |= quality.exit == "finalization_kept_validated_fallback" && quality.stopped == "none";
    budget_hit_with_line |= quality.stopped == "pv_budget" && quality.exit != "stop";
  }
  EXPECT_TRUE(finalization_without_stop);
  EXPECT_TRUE(budget_hit_with_line);
}

TEST_F(SettledRootMoveTest, ExitIsStopWithoutValidatedLineWhenExternallyStopped) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  const auto len = ProveAndStore(n);
  stop_ = true;

  (void)core_.ConstructPv(*n, PvConstructionRequest{len});

  EXPECT_EQ(core_.LastPvQuality().exit, "stop");
  EXPECT_EQ(core_.LastPvQuality().stopped, "search");
}

TEST_F(SettledRootMoveTest, StoppedIsNoneWhenConstructionFinishes) {
  ::TestNode n{kMateInNine, NodeType::kOrNode};
  const auto len = ProveAndStore(n);

  ASSERT_TRUE(core_.ConstructPv(*n, PvConstructionRequest{len}).has_value());

  EXPECT_NE(core_.LastPvQuality().exit, "stop");
  EXPECT_EQ(core_.LastPvQuality().stopped, "none");
}

}  // namespace
}  // namespace komori::search
