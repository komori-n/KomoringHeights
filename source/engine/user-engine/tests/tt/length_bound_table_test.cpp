#include "komori/tt/length_bound_table.hpp"

#include <cstdint>
#include <optional>

#include <gtest/gtest.h>
#include <types.h>

#include "komori/shogi/mate_len.hpp"
#include "komori/shogi/node.hpp"
#include "komori/shogi/typedefs.hpp"
#include "komori/tt/search_result.hpp"
#include "komori/tt/transposition_table.hpp"
#include "test_lib.hpp"

namespace komori::tt {
namespace {

constexpr Key kBoard = 0x334334;
constexpr Key kPath = 0x264264;
constexpr Hand kHand = HAND_ZERO;

DisprovenData Bound(std::uint32_t len, Depth repetition_start = kMaxDepthFromRoot) {
  return {repetition_start, kHand, MateLen{len}};
}

TEST(LengthBoundTableTest, ReturnsBoundsNotShorterThanQuery) {
  LengthBoundTable table;
  table.Store(kBoard, kHand, kPath, Bound(5));
  for (const std::uint32_t len : {0, 3, 5}) {
    SCOPED_TRACE(len);
    const auto found = table.Find(kBoard, kHand, kPath, MateLen{len});
    ASSERT_TRUE(found);
    EXPECT_EQ(found->Dn(), 0U);
    EXPECT_EQ(found->GetDisprovenData().len, MateLen{5});
    EXPECT_FALSE(found->GetDisprovenData().RepetitionStart());
  }
  EXPECT_FALSE(table.Find(kBoard, kHand, kPath, MateLen{6}));
}

TEST(LengthBoundTableTest, KeepsLongestBound) {
  LengthBoundTable table;
  table.Store(kBoard, kHand, kPath, Bound(5));
  table.Store(kBoard, kHand, kPath, Bound(3));
  EXPECT_TRUE(table.Find(kBoard, kHand, kPath, MateLen{5}));
  table.Store(kBoard, kHand, kPath, Bound(7));
  EXPECT_TRUE(table.Find(kBoard, kHand, kPath, MateLen{7}));
}

TEST(LengthBoundTableTest, KeepsZeroLength) {
  LengthBoundTable table;
  EXPECT_FALSE(table.Find(kBoard, kHand, kPath, MateLen::Zero()));
  table.Store(kBoard, kHand, kPath, Bound(0));
  EXPECT_TRUE(table.Find(kBoard, kHand, kPath, MateLen::Zero()));
  EXPECT_FALSE(table.Find(kBoard, kHand, kPath, MateLen{1}));
}

TEST(LengthBoundTableTest, SeparatesHandsAndBoards) {
  LengthBoundTable table;
  table.Store(kBoard, MakeHand<PAWN>(), kPath, Bound(5));
  EXPECT_TRUE(table.Find(kBoard, MakeHand<PAWN>(), kPath, MateLen{5}));
  EXPECT_FALSE(table.Find(kBoard, HAND_ZERO, kPath, MateLen{5}));
  EXPECT_FALSE(table.Find(kBoard, MakeHand<PAWN, PAWN>(), kPath, MateLen{5}));
  EXPECT_FALSE(table.Find(kBoard + 1, MakeHand<PAWN>(), kPath, MateLen{5}));
}

TEST(LengthBoundTableTest, PathDependentBoundHoldsOnlyOnItsPath) {
  LengthBoundTable table;
  table.Store(kBoard, kHand, kPath, Bound(5, /*repetition_start=*/2));
  EXPECT_FALSE(table.Find(kBoard, kHand, kPath + 1, MateLen::Zero()));
  const auto found = table.Find(kBoard, kHand, kPath, MateLen{5});
  ASSERT_TRUE(found);
  EXPECT_EQ(found->GetDisprovenData().repetition_start, 2);

  // 経路によらない下界があれば、短くてもそちらを使う。経路の印を親へ広げないためである。
  table.Store(kBoard, kHand, kPath, Bound(3));
  EXPECT_FALSE(table.Find(kBoard, kHand, kPath, MateLen{3})->GetDisprovenData().RepetitionStart());
  EXPECT_TRUE(table.Find(kBoard, kHand, kPath, MateLen{5})->GetDisprovenData().RepetitionStart());
}

TEST(LengthBoundTableTest, DropsBoundsWithoutLengthOrPath) {
  LengthBoundTable table;
  table.Store(kBoard, kHand, kPath, {kMaxDepthFromRoot, kHand, MateLen::Minus1()});
  // 深さの上限で打ち切った結果は、同じ経路でも成り立つとは限らない。
  table.Store(kBoard, kHand, kPath, Bound(5, kRepetitionStartDepthLimit));
  EXPECT_FALSE(table.Find(kBoard, kHand, kPath, MateLen::Zero()));
}

TEST(LengthBoundTableTest, NewGenerationForgetsBounds) {
  LengthBoundTable table;
  table.Store(kBoard, kHand, kPath, Bound(5));
  table.Store(kBoard + 1, kHand, kPath, Bound(5, /*repetition_start=*/2));
  table.NewGeneration();
  EXPECT_FALSE(table.Find(kBoard, kHand, kPath, MateLen::Zero()));
  table.Store(kBoard, kHand, kPath, Bound(1));
  EXPECT_TRUE(table.Find(kBoard, kHand, kPath, MateLen{1}));
  EXPECT_FALSE(table.Find(kBoard, kHand, kPath, MateLen{3}));
}

// 盤面の key を 1 ずつ変えても上位の bit は変わらないので、全てが同じバケットに入る。
TEST(LengthBoundTableTest, FullBucketEvictsShortestBound) {
  LengthBoundTable table;
  for (const std::uint32_t len : {9, 2, 7, 8, 6}) {
    table.Store(kBoard + len, kHand, kPath, Bound(len));
  }
  for (const std::uint32_t len : {9, 7, 8, 6}) {
    EXPECT_TRUE(table.Find(kBoard + len, kHand, kPath, MateLen{len})) << len;
  }
  EXPECT_FALSE(table.Find(kBoard + 2, kHand, kPath, MateLen{2}));
}

class LengthBoundsInTtTest : public testing::Test {
 protected:
  LengthBoundsInTtTest() { tt_.Resize(1); }

  SearchResult Retrieve(const Node& n, MateLen len) { return tt_.Retrieve<LookupMode::kExactLen>(n, len).result; }

  TranspositionTable tt_{};
  LengthBoundTable bounds_{};
  ::TestNode node_{"4k4/9/4G4/9/9/9/9/9/9 b P2r2b3g4s4n4l17p 1", NodeType::kOrNode};
  Node other_path_{node_.Pos(), NodeType::kOrNode, node_->GetPathKey() + 1, node_->GetDepth()};
};

TEST_F(LengthBoundsInTtTest, FiniteDisproofIsKeptOnlyWhileAttached) {
  tt_.Store(*node_, SearchResult::MakeDisproven(node_->OrHand(), MateLen::Zero()));
  EXPECT_NE(Retrieve(*node_, MateLen::Zero()).Dn(), 0U);

  tt_.SetLengthBounds(&bounds_);
  EXPECT_NE(Retrieve(*node_, MateLen::Zero()).Dn(), 0U);
  tt_.Store(*node_, SearchResult::MakeDisproven(node_->OrHand(), MateLen::Zero()));
  EXPECT_EQ(Retrieve(*node_, MateLen::Zero()).Dn(), 0U);
  EXPECT_EQ(Retrieve(other_path_, MateLen::Zero()).Dn(), 0U);
  EXPECT_NE(Retrieve(*node_, MateLen{1}).Dn(), 0U);
  // 手数の上限の無い探索では、手数つきの不詰は不詰ではない。
  EXPECT_NE(tt_.Retrieve<LookupMode::kExactLen>(*node_).result.Dn(), 0U);
  EXPECT_NE(Retrieve(*node_, MateLen::MaxLen()).Dn(), 0U);

  tt_.SetLengthBounds(nullptr);
  EXPECT_NE(Retrieve(*node_, MateLen::Zero()).Dn(), 0U);
}

TEST_F(LengthBoundsInTtTest, RepetitionBoundStaysOnItsPath) {
  tt_.SetLengthBounds(&bounds_);
  tt_.Store(*node_, SearchResult::MakeRepetition(node_->OrHand(), /*repetition_start=*/1, MateLen{5}));
  EXPECT_EQ(Retrieve(*node_, MateLen{5}).GetNodeState(), NodeState::kRepetition);
  EXPECT_FALSE(Retrieve(other_path_, MateLen{5}).IsFinal());
}

TEST_F(LengthBoundsInTtTest, ProofInTtWinsOverBound) {
  tt_.SetLengthBounds(&bounds_);
  tt_.Store(*node_, SearchResult::MakeDisproven(node_->OrHand(), MateLen{5}));
  tt_.Store(*node_, SearchResult::MakeProven(node_->OrHand(), MateLen{3}, 0));
  EXPECT_EQ(Retrieve(*node_, MateLen{5}).Pn(), 0U);
  EXPECT_EQ(Retrieve(*node_, MateLen{1}).Dn(), 0U);
}

}  // namespace
}  // namespace komori::tt
