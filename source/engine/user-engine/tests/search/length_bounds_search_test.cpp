#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <unordered_set>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/memo_exact_solver.hpp"
#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/move_picker.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/length_bound_table.hpp"
#include "komori/tt/search_result.hpp"
#include "komori/tt/transposition_table.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

constexpr std::uint64_t kNodeLimit = 1'000'000;

/// `SearchWithinNodes` が使う手数の下界の表(`tt::LengthBoundTable`)の使い方。
class LengthBoundsSearchTest : public testing::Test {
 protected:
  LengthBoundsSearchTest() {
    tt_.Resize(16);
    core_->SetUseLengthBounds(true);
  }

  std::optional<tt::SearchResult> Explore(PvCorePort& core, Node& n, std::uint32_t len) {
    n.Pos().set_nodes(&nodes_);
    return core.SearchWithinNodes(n, kNodeLimit, &spent_, MateLen{len}, /*explore_to_len=*/true);
  }

  std::uint64_t ReservedBytes() { return core_->SharedPvMemoryBudget()->Used(); }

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
  std::unique_ptr<SearchCore> core_{std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, 1, false)};
  std::uint64_t spent_{0};
};

// 9 手詰。
constexpr const char* kMateIn9 = "7k1/9/8R/9/9/9/9/9/K8 b B 1";

TEST_F(LengthBoundsSearchTest, FindsSameMateWithFewerNodes) {
  std::uint64_t nodes_without_table = 0;
  for (const bool use_table : {false, true}) {
    SCOPED_TRACE(use_table);
    core_->SetUseLengthBounds(use_table);
    tt_.Clear();
    ::TestNode n{kMateIn9, NodeType::kOrNode};
    const auto no_mate = Explore(*core_, *n, 7);
    ASSERT_TRUE(no_mate);
    EXPECT_EQ(no_mate->Dn(), 0U);
    EXPECT_EQ(no_mate->GetDisprovenData().len, MateLen{7});
    if (use_table) {
      EXPECT_LT(spent_, nodes_without_table);
    }
    nodes_without_table = spent_;
    const auto mate = Explore(*core_, *n, 9);
    ASSERT_TRUE(mate);
    EXPECT_EQ(mate->Pn(), 0U);
    EXPECT_EQ(mate->GetProvenData().len, MateLen{9});
  }
}

TEST_F(LengthBoundsSearchTest, AllocatesOnlyForLargeBoundedSearch) {
  ::TestNode n{kMateIn9, NodeType::kOrNode};
  const auto budget = core_->SharedPvMemoryBudget();
  core_->SearchWithinNodes(*n, kNodeLimit, nullptr, MateLen::MaxLen(), /*explore_to_len=*/true);
  core_->SearchWithinNodes(*n, kNodeLimit, nullptr, MateLen{7}, /*explore_to_len=*/false);
  core_->SearchWithinNodes(*n, kPvSmallProbeLimit, nullptr, MateLen{7}, /*explore_to_len=*/true);
  core_->SetUseLengthBounds(false);
  Explore(*core_, *n, 7);
  EXPECT_EQ(budget->Used(), 0U);

  core_->SetUseLengthBounds(true);
  Explore(*core_, *n, 7);
  EXPECT_EQ(budget->Used(), tt::LengthBoundTable::kBytes);
  Explore(*core_, *n, 7);
  EXPECT_EQ(budget->Used(), tt::LengthBoundTable::kBytes);
  core_.reset();
  EXPECT_EQ(budget->Used(), 0U);
}

TEST_F(LengthBoundsSearchTest, SearchesWithoutTableWhenBudgetIsShort) {
  ::TestNode n{kMateIn9, NodeType::kOrNode};
  const auto budget = core_->SharedPvMemoryBudget();
  const auto rest = tt::LengthBoundTable::kBytes - 1;
  ASSERT_TRUE(budget->Reserve(budget->Limit() - rest));
  EXPECT_EQ(Explore(*core_, *n, 7)->Dn(), 0U);
  EXPECT_EQ(budget->Remaining(), rest);
  // 入らなかったことを、手順構築の予算が尽きた扱いにしない。
  EXPECT_FALSE(budget->Hit());
}

/// 3 手目の OR 局面に置いた 1 手詰めの証明の有無で、根の 3 手詰めの有無が変わる局面。▲1二歩には△2一玉しか無い。
class LengthBoundsMixingTest : public LengthBoundsSearchTest {
 protected:
  void StoreMateAfterForcedReply(tt::TranspositionTable& tt) {
    const auto after_drop = n_->DoMoveScoped(drop_);
    const MovePicker replies{*n_};
    ASSERT_EQ(replies.size(), 1U);
    const auto after_reply = n_->DoMoveScoped(replies.begin()->move);
    tt.Store(*n_, tt::SearchResult::MakeProven(n_->OrHand(), MateLen{1}, 0));
  }

  /// `excluded` を除いた根の手から、手数の上限だけを付けて探索する。
  tt::SearchResult SearchExcluding(const std::unordered_set<Move>& excluded) {
    const ScopedExpansion scope{*core_, *n_, VisitState::kFirstVisit, MateLen{3}, ExactLenTag{}};
    return core_->IterativeDeepeningSearch(*n_, excluded, MateLen{3});
  }

  ::TestNode n_{"8k/9/7G1/9/9/9/9/9/9 b P2r2b3g4s4n4l17p 1", NodeType::kOrNode};
  Move drop_{make_move_drop(PAWN, SQ_12, BLACK)};
};

TEST_F(LengthBoundsMixingTest, ShareBoundsOnlyWhileKept) {
  {
    const auto keep = core_->KeepLengthBounds();
    EXPECT_EQ(Explore(*core_, *n_, 3)->Dn(), 0U);
    StoreMateAfterForcedReply(tt_);
    // 同じ世代のままなら、証明を書く前に覚えた下界を使う。
    EXPECT_EQ(Explore(*core_, *n_, 3)->Dn(), 0U);
  }
  EXPECT_EQ(Explore(*core_, *n_, 3)->Pn(), 0U);
}

TEST_F(LengthBoundsMixingTest, KeptBoundsStartEmpty) {
  EXPECT_EQ(Explore(*core_, *n_, 3)->Dn(), 0U);
  StoreMateAfterForcedReply(tt_);
  const auto keep = core_->KeepLengthBounds();
  EXPECT_EQ(Explore(*core_, *n_, 3)->Pn(), 0U);
}

TEST_F(LengthBoundsMixingTest, ConstructionWritesBetweenSearchesAreSeen) {
  EXPECT_EQ(Explore(*core_, *n_, 3)->Dn(), 0U);
  StoreMateAfterForcedReply(tt_);
  EXPECT_EQ(Explore(*core_, *n_, 3)->Pn(), 0U);
}

TEST_F(LengthBoundsMixingTest, RolledBackTrialLeavesNoBounds) {
  core_->BeginTtWriteUndo();
  EXPECT_EQ(Explore(*core_, *n_, 3)->Dn(), 0U);
  core_->RollbackTtWriteUndo();
  StoreMateAfterForcedReply(tt_);
  EXPECT_EQ(Explore(*core_, *n_, 3)->Pn(), 0U);
}

TEST_F(LengthBoundsMixingTest, SearchWithExcludedRootMovesIsSeparate) {
  const auto keep = core_->KeepLengthBounds();
  EXPECT_EQ(Explore(*core_, *n_, 3)->Dn(), 0U);
  StoreMateAfterForcedReply(tt_);
  // 表に残る下界を読むと、証明を書いた後も「3 手以内には詰まない」と答える。
  EXPECT_NE(SearchExcluding({}).Dn(), 0U);
}

TEST_F(LengthBoundsMixingTest, ExcludedRootSearchLeavesNoBounds) {
  StoreMateAfterForcedReply(tt_);
  const auto keep = core_->KeepLengthBounds();
  EXPECT_EQ(SearchExcluding({drop_}).Dn(), 0U);
  EXPECT_EQ(Explore(*core_, *n_, 3)->Pn(), 0U);
}

TEST_F(LengthBoundsMixingTest, PrivateTtIsSeparate) {
  const auto keep = core_->KeepLengthBounds();
  EXPECT_EQ(Explore(*core_, *n_, 3)->Dn(), 0U);
  const auto reserved = ReservedBytes();

  tt::TranspositionTable private_tt;
  private_tt.Resize(1);
  StoreMateAfterForcedReply(private_tt);
  const auto private_core = static_cast<PvCorePort&>(*core_).MakePrivateCore(private_tt, root_moves_);
  EXPECT_EQ(Explore(*private_core, *n_, 3)->Pn(), 0U);
  EXPECT_EQ(ReservedBytes(), reserved);
}

// ▲1九飛に合駒を打つと実際の手数は延びるが、どの合駒も無駄合なので返却則では 1 手詰めである。
TEST_F(LengthBoundsSearchTest, ReturnRuleReadIgnoresPlayedLengthBounds) {
  ::TestNode n{"7lk/9/7G1/9/9/9/9/9/R8 b r2b3g4s4n3l18p 1", NodeType::kOrNode};
  const auto keep = core_->KeepLengthBounds();
  const auto played = Explore(*core_, *n, 1);
  EXPECT_EQ(played->Dn(), 0U);
  EXPECT_EQ(played->GetDisprovenData().len, MateLen{1});
  auto solver = core_->MakeMemoExactSolver(100'000);
  EXPECT_EQ(solver.Shortest(*n, 99), 1);
}

}  // namespace
}  // namespace komori::search
