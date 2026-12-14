// 探索深さ上限 kMaxDepthFromRoot での打切りが千日手と区別され、root で timeout になることを確かめる。
#include <atomic>
#include <limits>
#include <memory>

#include <gtest/gtest.h>
#include <thread.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/engine/komoring_heights.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

// 最短9手詰め。通常の探索は13手の詰みを返す。
constexpr char kMateInNine[] = "7k1/9/8R/9/9/9/9/9/K8 b B 1";

class SearchCoreDepthLimitMarkTest : public testing::Test {
 protected:
  SearchCoreDepthLimitMarkTest()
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

  // 深さ depth の OR局面として sfen を詰み探索する。
  tt::SearchResult SearchAt(const char* sfen, Depth depth) {
    tt_.Clear();
    Position pos;
    StateInfo state;
    pos.set(sfen, &state, Threads[0]);
    pos.set_nodes(&nodes_);
    Node n{pos, NodeType::kOrNode, 33, depth};
    core_.PushExpansion(n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto result = core_.IterativeDeepeningSearch(n, {});
    core_.PopExpansion();
    return result;
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

// 深さ+詰み手数が上限を越える詰みは、通常の千日手と区別した深さ上限の印で返る。
TEST_F(SearchCoreDepthLimitMarkTest, MateBeyondDepthLimitBecomesRepetition) {
  const auto shallow = SearchAt(kMateInNine, 0);
  ASSERT_EQ(shallow.Pn(), 0U);
  EXPECT_EQ(shallow.GetProvenData().len, MateLen{13});

  // 上限の手前では探索の地平が切られ、詰み探索より短い最短9手詰めを返す。
  const auto near = SearchAt(kMateInNine, kMaxDepthFromRoot - 8);
  ASSERT_EQ(near.Pn(), 0U);
  EXPECT_EQ(near.GetProvenData().len, MateLen{9});

  const auto beyond = SearchAt(kMateInNine, kMaxDepthFromRoot - 7);
  ASSERT_EQ(beyond.Dn(), 0U);
  EXPECT_TRUE(beyond.GetDisprovenData().RepetitionStart());
  EXPECT_EQ(beyond.GetDisprovenData().repetition_start, kRepetitionStartDepthLimit);
}

// 深さ上限の印は千日手として扱われるが、root の報告では不詰でなく timeout になる。
TEST_F(SearchCoreDepthLimitMarkTest, RootReportsDepthLimitMarkAsTimeout) {
  const auto limit = tt::SearchResult::MakeRepetition(HAND_ZERO, kRepetitionStartDepthLimit);
  EXPECT_EQ(limit.GetNodeState(), NodeState::kRepetition);
  EXPECT_EQ(detail::RootReportState(limit), NodeState::kUnknown);

  // 通常の千日手と深さ0の不詰は、従来どおり不詰として報告する。
  EXPECT_EQ(detail::RootReportState(tt::SearchResult::MakeRepetition(HAND_ZERO, 0)), NodeState::kRepetition);
  EXPECT_EQ(detail::RootReportState(tt::SearchResult::MakeDisproven(HAND_ZERO)), NodeState::kDisproven);
}

}  // namespace
// node 上限が子の証明確定と同時に来ても、証明済みの子を root の結果へ反映して返す。
TEST(SearchCoreStopBoundaryTest, StopAtChildProofKeepsProvenRoot) {
  const auto run = [](std::uint64_t limit, std::uint64_t* used) {
    std::atomic_uint64_t nodes{0};
    NodeCounters node_counters{&nodes};
    std::atomic_bool stop{false};
    auto tt = std::make_unique<tt::TranspositionTable>();
    tt->Resize(16);
    RootMoves root_moves;
    auto monitor = std::make_unique<SearchMonitor>(Span<std::atomic_uint64_t*>{node_counters}, &stop,
                                                   /*tt_capacity=*/1,
                                                   /*pv_interval_ms=*/1000,
                                                   /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(), limit,
                                                   /*num_threads=*/1);
    auto core = std::make_unique<SearchCore>(*monitor, *tt, root_moves, 0, false, false, 1, false);
    Position pos;
    StateInfo state;
    pos.set(kMateInNine, &state, Threads[0]);
    pos.set_nodes(&nodes);
    Node n{pos, NodeType::kOrNode, 33, 0};
    core->PushExpansion(n, VisitState::kFirstVisit, MateLen::MaxLen(), ExactLenTag{});
    const auto result = core->IterativeDeepeningSearch(n, {});
    core->PopExpansion();
    if (used != nullptr) {
      *used = nodes.load();
    }
    return result.Pn() == 0;
  };
  std::uint64_t used = 0;
  ASSERT_TRUE(run(std::numeric_limits<std::uint64_t>::max(), &used));
  ASSERT_GT(used, 2U);
  // 証明に必要な node 数ちょうどの上限でも、証明を捨てない。
  for (std::uint64_t limit = used; limit <= used + 1; ++limit) {
    EXPECT_TRUE(run(limit, nullptr)) << "limit=" << limit << " used=" << used;
  }
  // 上限が足りなければ証明は返らない。
  EXPECT_FALSE(run(used / 2, nullptr));
}

}  // namespace komori::search
