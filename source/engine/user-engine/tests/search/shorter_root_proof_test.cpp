#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/engine/komoring_heights_root_retsq.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/transposition_table.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

constexpr std::uint64_t kNodeLimit = 1'000'000;

class SearchMateOrRollbackTest : public testing::Test {
 protected:
  SearchMateOrRollbackTest() {
    tt_.Resize(16);
    core_.BeginTtWriteUndo();
  }
  ~SearchMateOrRollbackTest() override { core_.CommitTtWriteUndo(); }

  /// 根の手を指した後の証明のうち、最短の手数。
  std::optional<MateLen> ShortestProvenChildLen(Node& n) {
    std::optional<MateLen> shortest;
    for (const auto& move : MovePicker{n}) {
      if (const auto len = core_.ProvenLenAfter(n, move.move); len && (!shortest || *len < *shortest)) {
        shortest = len;
      }
    }
    return shortest;
  }

  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                         &stop_,
                         /*pv_interval_ms=*/1000,
                         /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                         std::numeric_limits<std::uint64_t>::max(),
                         /*num_threads=*/1};
  SearchCore core_{monitor_, tt_, root_moves_, 0, false, 1, false};
  std::uint64_t spent_{0};
};

// 9 手詰。
constexpr const char* kMateIn9 = "7k1/9/8R/9/9/9/9/9/K8 b B 1";
constexpr auto kKeepGoing = [] { return false; };

TEST_F(SearchMateOrRollbackTest, KeepsProofOfFoundMate) {
  ::TestNode n{kMateIn9, NodeType::kOrNode};
  n->Pos().set_nodes(&nodes_);
  EXPECT_TRUE(detail::SearchMateOrRollback(core_, *n, MateLen{9}, kNodeLimit, kKeepGoing, &spent_));
  EXPECT_GT(spent_, 0U);
  EXPECT_EQ(ShortestProvenChildLen(*n), MateLen{8});
}

TEST_F(SearchMateOrRollbackTest, LeavesNoWritesUnlessMateIsFound) {
  ::TestNode n{kMateIn9, NodeType::kOrNode};
  n->Pos().set_nodes(&nodes_);
  EXPECT_FALSE(detail::SearchMateOrRollback(core_, *n, MateLen{7}, kNodeLimit, kKeepGoing, &spent_));
  EXPECT_GT(spent_, 100U);
  EXPECT_LT(spent_, kNodeLimit);
  EXPECT_EQ(core_.TtWriteUndoRecords(), 0U);

  EXPECT_FALSE(detail::SearchMateOrRollback(core_, *n, MateLen{9}, 100, kKeepGoing, &spent_));
  EXPECT_GE(spent_, 100U);
  EXPECT_EQ(core_.TtWriteUndoRecords(), 0U);
  EXPECT_FALSE(ShortestProvenChildLen(*n));
}

// 読みの下界が上がって詰まないと分かった回は、読み切らずに止める。
TEST_F(SearchMateOrRollbackTest, GivesUpBetweenSlices) {
  // 無双75番(225手)。
  ::TestNode n{"1pg2p1l1/3gG1n2/6S2/1Sbp5/2p2s2L/1l2P1+p2/LR4+R2/k6P1/2+p+s1G1+p1 b B6P3n3p 1", NodeType::kOrNode};
  n->Pos().set_nodes(&nodes_);
  int checks = 0;
  EXPECT_FALSE(detail::SearchMateOrRollback(core_, *n, MateLen{99}, kNodeLimit, [&] { return ++checks > 1; }, &spent_));
  EXPECT_EQ(checks, 2);
  EXPECT_GT(spent_, 0U);
  EXPECT_LT(spent_, kNodeLimit / 2);
  EXPECT_EQ(core_.TtWriteUndoRecords(), 0U);

  EXPECT_FALSE(detail::SearchMateOrRollback(core_, *n, MateLen{99}, kNodeLimit, [] { return true; }, &spent_));
  EXPECT_EQ(spent_, 0U);
}

}  // namespace
}  // namespace komori::search
