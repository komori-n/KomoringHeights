#include <atomic>
#include <charconv>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/report/search_info_reporter.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

class SearchCorePvOrSelectionTest : public testing::Test {
 protected:
  SearchCorePvOrSelectionTest()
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

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

TEST_F(SearchCorePvOrSelectionTest, PrefersPromotionForEquivalentCandidates) {
  ::TestNode n{"8k/4R1g2/7L1/7N1/9/9/9/9/K8 b - 1", NodeType::kOrNode};
  const Move promote = USI::to_move(n->Pos(), "5b5a+");
  const Move non_promote = USI::to_move(n->Pos(), "5b5a");
  ASSERT_NE(promote, MOVE_NONE);
  ASSERT_NE(non_promote, MOVE_NONE);
  ASSERT_EQ(Mate::mate_1ply_for_pv(n->Pos()), MOVE_NONE);

  Move expected_response = MOVE_NONE;
  Move expected_mate = MOVE_NONE;
  for (const Move first : {promote, non_promote}) {
    const auto first_scope = n->DoMoveScoped(first);
    const Move response = USI::to_move(n->Pos(), "3b3a");
    ASSERT_NE(response, MOVE_NONE);
    const MoveList<LEGAL_ALL> evasions{n->Pos()};
    std::vector<Move> evasion_moves;
    for (const ExtMove evasion : evasions) {
      evasion_moves.push_back(evasion.move);
    }
    ASSERT_EQ(evasions.size(), 1) << USI::move(evasion_moves);
    EXPECT_TRUE(evasions.contains(response));

    const auto response_scope = n->DoMoveScoped(response);
    const Move mate = USI::to_move(n->Pos(), is_promote(first) ? "5a3a" : "5a3a+");
    ASSERT_NE(mate, MOVE_NONE);
    if (first == promote) {
      expected_response = response;
      expected_mate = mate;
    }
    const auto mate_scope = n->DoMoveScoped(mate);
    EXPECT_TRUE(n->Pos().in_check());
    EXPECT_EQ(MoveList<LEGAL_ALL>(n->Pos()).size(), 0);
  }

  const auto pv = core_.ConstructPv(*n, {MateLen{3}});

  ASSERT_TRUE(pv.has_value());
  ASSERT_EQ(pv->size(), 3);
  EXPECT_EQ((*pv)[0], promote);
  EXPECT_EQ((*pv)[1], expected_response);
  EXPECT_EQ((*pv)[2], expected_mate);
}

}  // namespace
}  // namespace komori::search
