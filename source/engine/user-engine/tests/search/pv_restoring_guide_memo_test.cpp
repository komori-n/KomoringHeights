#include <gtest/gtest.h>

#include "komori/search/pv/resolve/restoring_guide_memo.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
constexpr char kOne[] = "4k4/9/9/9/9/9/9/9/4K4 b L 1";
constexpr char kTwo[] = "4k4/9/9/9/9/9/9/9/4K4 b 2L 1";
const Move kMove = make_move_drop(LANCE, SQ_52, BLACK);
const Move kOther = make_move_drop(LANCE, SQ_42, BLACK);

TEST(PvRestoringGuideMemoTest, ReusesSelectionAcrossPathsButChargesEveryLookup) {
  TestNode node{kOne, NodeType::kOrNode};
  tt::TranspositionTable table;
  table.Resize(1);
  table.StoreProtected(*node, tt::SearchResult::MakeProven(node->OrHand(), MateLen{7}, 0, kMove));
  PvRestoringGuideMemo memo{table};
  std::uint64_t reads = 0;
  const auto consume = [&] {
    ++reads;
    return true;
  };
  ASSERT_EQ(memo.Lookup(*node, consume), Move16{kMove});
  EXPECT_EQ(reads, memo.physical_slots + 1);
  const auto path = node->GetPathKey();
  node->DoMove(make_move(SQ_59, SQ_58, B_KING));
  node->DoMove(make_move(SQ_51, SQ_52, W_KING));
  node->DoMove(make_move(SQ_58, SQ_59, B_KING));
  node->DoMove(make_move(SQ_52, SQ_51, W_KING));
  EXPECT_NE(path, node->GetPathKey());
  const auto slots = memo.physical_slots;
  reads = 0;
  EXPECT_EQ(memo.Lookup(*node, consume), Move16{kMove});
  EXPECT_EQ(reads, 1U);
  EXPECT_EQ(memo.physical_slots, slots);
  EXPECT_EQ(memo.hits, 1U);
  EXPECT_FALSE(memo.Lookup(*node, kAlwaysFalse));
  EXPECT_EQ(memo.hits, 1U);  // hitも停止判定を省かない。
}

TEST(PvRestoringGuideMemoTest, UsesCurrentAttackerHand) {
  TestNode one{kOne, NodeType::kOrNode}, two{kTwo, NodeType::kOrNode};
  tt::TranspositionTable table;
  table.Resize(1);
  table.StoreProtected(*one, tt::SearchResult::MakeProven(one->OrHand(), MateLen{7}, 0, kMove));
  table.StoreProtected(*two, tt::SearchResult::MakeProven(two->OrHand(), MateLen{3}, 0, kOther));
  PvRestoringGuideMemo memo{table};
  EXPECT_EQ(memo.Lookup(*one, kAlwaysTrue), Move16{kMove});
  EXPECT_EQ(memo.Lookup(*two, kAlwaysTrue), Move16{kOther});
  EXPECT_EQ(memo.Size(), 2U);
  EXPECT_EQ(memo.hits, 0U);
}

TEST(PvRestoringGuideMemoTest, PartialScanIsNotCachedAndCapacityFallsBack) {
  TestNode node{kOne, NodeType::kOrNode};
  tt::TranspositionTable table;
  table.Resize(1);
  table.StoreProtected(*node, tt::SearchResult::MakeProven(node->OrHand(), MateLen{7}, 0, kMove));
  PvRestoringGuideMemo memo{table, 0};
  std::uint64_t reads = 0;
  EXPECT_FALSE(memo.Lookup(*node, [&] { return ++reads <= 2; }));
  EXPECT_EQ(memo.Size(), 0U);
  EXPECT_EQ(memo.capacity_fallbacks, 0U);
  EXPECT_EQ(memo.Lookup(*node, kAlwaysTrue), Move16{kMove});
  EXPECT_EQ(memo.Size(), 0U);
  EXPECT_EQ(memo.capacity_fallbacks, 1U);
  EXPECT_EQ(memo.Lookup(*node, kAlwaysTrue), Move16{kMove});
  EXPECT_EQ(memo.hits, 0U);
}

TEST(PvRestoringGuideMemoTest, CompletedNegativeLivesOnlyWithinImmutablePass) {
  TestNode node{kOne, NodeType::kOrNode};
  tt::TranspositionTable table;
  table.Resize(1);
  {
    PvRestoringGuideMemo memo{table};
    EXPECT_FALSE(memo.Lookup(*node, kAlwaysTrue));
    EXPECT_FALSE(memo.Lookup(*node, kAlwaysTrue));
    EXPECT_EQ(memo.hits, 1U);
    EXPECT_EQ(memo.Size(), 1U);
  }
  table.StoreProtected(*node, tt::SearchResult::MakeProven(node->OrHand(), MateLen{7}, 0, kMove));
  PvRestoringGuideMemo next{table};
  EXPECT_EQ(next.Lookup(*node, kAlwaysTrue), Move16{kMove});
  EXPECT_EQ(next.hits, 0U);
}

TEST(PvRestoringGuideMemoTest, MemoryIsReservedBeforeAllocationAndReleasedAfterPass) {
  TestNode node{kOne, NodeType::kOrNode};
  tt::TranspositionTable table;
  table.Resize(1);
  const auto bytes = PvRestoringGuideMemo::ReservationBytes(1);
  auto owner = std::make_shared<PvMemoryBudget>(bytes);
  PvMemoryBudgetScope outer{owner, 0};
  {
    PvRestoringGuideMemo memo{table, 1};
    ASSERT_TRUE(memo.Ready());
    EXPECT_EQ(owner->Used(), bytes);
    EXPECT_FALSE(memo.Lookup(*node, kAlwaysTrue));
    EXPECT_EQ(memo.Size(), 1U);
  }
  EXPECT_EQ(owner->Used(), 0U);
  PvRestoringGuideMemo too_large{table, 2};
  EXPECT_FALSE(too_large.Ready());
  EXPECT_FALSE(too_large.Lookup(*node, kAlwaysTrue));
  EXPECT_EQ(too_large.lookups, 0U);
  EXPECT_EQ(owner->Used(), 0U);
  EXPECT_EQ(PvRestoringGuideMemo::ReservationBytes(SIZE_MAX), PvRestoringGuideMemo::ReservationBytes());
}
}  // namespace
}  // namespace komori::search
