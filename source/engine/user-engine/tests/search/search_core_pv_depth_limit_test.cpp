#include <array>
#include <atomic>
#include <limits>
#include <memory>
#include <ostream>
#include <string>

#include <gtest/gtest.h>
#include <thread.h>
#include <usi.h>

#include "komori/search/core/search_core.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

constexpr char kCycleSfen[] = "8k/5G3/6GR1/7N1/9/9/9/9/K8 b - 1";
constexpr std::array<const char*, 4> kCycleMoves{"2c1c", "1a2a", "1c2c", "2a1a"};

struct LenPattern {
  std::array<MateLen, 3> child_lens;
  const char* name;
};

void PrintTo(const LenPattern& pattern, std::ostream* out) {
  *out << pattern.name;
}

class SearchCorePvDepthLimitTest : public testing::TestWithParam<LenPattern> {
 protected:
  SearchCorePvDepthLimitTest()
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

  static Move CycleMove(const Node& n) {
    const std::size_t index = static_cast<std::size_t>(n.GetDepth()) % kCycleMoves.size();
    return USI::to_move(n.Pos(), kCycleMoves[index]);
  }

  static void AdvanceToDepth(Node& n, Depth target_depth) {
    while (n.GetDepth() < target_depth) {
      const Move move = CycleMove(n);
      ASSERT_NE(move, MOVE_NONE);
      ASSERT_TRUE(n.Pos().legal(move));
      n.DoMove<kSkipRepetitionJudge>(move);
    }
  }

  void StoreChildRecords(Node& n, const std::array<MateLen, 3>& child_lens) {
    for (const MateLen child_len : child_lens) {
      const Move move = CycleMove(n);
      ASSERT_NE(move, MOVE_NONE);
      ASSERT_TRUE(n.Pos().legal(move));
      n.DoMove<kSkipRepetitionJudge>(move);
      tt_.StoreProvenForPv(n, tt::SearchResult::MakeProven(n.OrHand(), child_len, 0), true);
    }
    for ([[maybe_unused]] const MateLen child_len : child_lens) {
      n.UndoMove<kSkipRepetitionJudge>();
    }
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

TEST_P(SearchCorePvDepthLimitTest, ReturnsFailureAndRollsBackAtDepthLimit) {
  Position pos;
  StateInfo state;
  pos.set(kCycleSfen, &state, Threads[0]);
  auto n = std::make_unique<Node>(pos, NodeType::kOrNode);
  AdvanceToDepth(*n, kMaxDepthFromRoot - 3);
  ASSERT_EQ(n->GetNodeType(), NodeType::kAndNode);

  StoreChildRecords(*n, GetParam().child_lens);
  const Depth original_depth = n->GetDepth();
  const std::string original_sfen = n->Pos().sfen();

  const auto pv = core_.ConstructPv(*n, {MateLen{3}});

  EXPECT_FALSE(pv.has_value());
  EXPECT_EQ(n->GetDepth(), original_depth);
  EXPECT_EQ(n->Pos().sfen(), original_sfen);
}

INSTANTIATE_TEST_SUITE_P(NonMonotonicLen,
                         SearchCorePvDepthLimitTest,
                         testing::Values(LenPattern{{MateLen{3}, MateLen{3}, MateLen{3}}, "Equal"},
                                         LenPattern{{MateLen{4}, MateLen{5}, MateLen{6}}, "Increasing"},
                                         LenPattern{{MateLen{4}, MateLen{3}, MateLen{4}}, "Oscillating"}),
                         [](const testing::TestParamInfo<LenPattern>& info) { return info.param.name; });

}  // namespace
}  // namespace komori::search
