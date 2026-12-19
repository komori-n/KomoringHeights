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
                 /*tt_capacity=*/1,
                 /*pv_interval_ms=*/1000,
                 /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                 std::numeric_limits<std::uint64_t>::max(),
                 /*num_threads=*/1},
        core_{monitor_, tt_, root_moves_, 0, false, false, 1, false} {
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

}  // namespace
}  // namespace komori::search
