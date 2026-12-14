#include "komori/search/expansion/move_result_comparer.hpp"

#include <gtest/gtest.h>

#include "test_lib.hpp"

namespace komori::search {
namespace {

MoveResult Wrap(const tt::SearchResult& result, int value = 0) {
  return {result, {MOVE_NONE, value}, NO_PIECE_TYPE};
}

TEST(MoveResultComparerTest, PreferMateLenBeforeFewerUnusedPieces) {
  const Hand parent_hand = MakeHand<PAWN>();
  const auto fewer_unused = tt::SearchResult::MakeProven(parent_hand, MateLen{9}, 0);
  const auto shorter = tt::SearchResult::MakeProven(HAND_ZERO, MateLen{1}, 0);
  const MoveResultComparer comparer{parent_hand, NodeType::kOrNode};

  EXPECT_FALSE(comparer({fewer_unused, {MOVE_NONE, 0}, NO_PIECE_TYPE}, {shorter, {MOVE_NONE, 0}, NO_PIECE_TYPE}));
  EXPECT_TRUE(comparer({shorter, {MOVE_NONE, 0}, NO_PIECE_TYPE}, {fewer_unused, {MOVE_NONE, 0}, NO_PIECE_TYPE}));
}

TEST(MoveResultComparerTest, PreferFewerUnusedPiecesAfterMateLen) {
  const Hand parent_hand = MakeHand<PAWN>();
  const auto fewer_unused = tt::SearchResult::MakeProven(parent_hand, MateLen{5}, 0);
  const auto more_unused = tt::SearchResult::MakeProven(HAND_ZERO, MateLen{5}, 0);
  const MoveResultComparer comparer{parent_hand, NodeType::kOrNode};

  EXPECT_TRUE(comparer({fewer_unused, {MOVE_NONE, 0}, NO_PIECE_TYPE}, {more_unused, {MOVE_NONE, 0}, NO_PIECE_TYPE}));
  EXPECT_FALSE(comparer({more_unused, {MOVE_NONE, 0}, NO_PIECE_TYPE}, {fewer_unused, {MOVE_NONE, 0}, NO_PIECE_TYPE}));
}

TEST(MoveResultComparerTest, AccountForDrop) {
  const Hand parent_hand = MakeHand<PAWN>();
  const auto result = tt::SearchResult::MakeProven(HAND_ZERO, MateLen{5}, 0);
  const MoveResultComparer comparer{parent_hand, NodeType::kOrNode};
  const ExtMove drop{make_move_drop(PAWN, SQ_52, BLACK), 0};

  EXPECT_TRUE(comparer({result, drop, NO_PIECE_TYPE}, {result, {MOVE_NONE, 0}, NO_PIECE_TYPE}));
  EXPECT_FALSE(comparer({result, {MOVE_NONE, 0}, NO_PIECE_TYPE}, {result, drop, NO_PIECE_TYPE}));
}

TEST(MoveResultComparerTest, AccountForUnusedCapturedPiece) {
  const auto result = tt::SearchResult::MakeProven(HAND_ZERO, MateLen{5}, 0);
  const MoveResultComparer comparer{HAND_ZERO, NodeType::kOrNode};

  EXPECT_TRUE(comparer({result, {MOVE_NONE, 0}, NO_PIECE_TYPE}, {result, {MOVE_NONE, 0}, PAWN}));
  EXPECT_FALSE(comparer({result, {MOVE_NONE, 0}, PAWN}, {result, {MOVE_NONE, 0}, NO_PIECE_TYPE}));
}

TEST(MoveResultComparerTest, UseSearchResultThenMoveValue) {
  const auto better = tt::SearchResult::MakeFirstVisit(2, 4);
  const auto worse = tt::SearchResult::MakeFirstVisit(3, 4);
  const MoveResultComparer comparer{HAND_ZERO, NodeType::kOrNode};

  EXPECT_TRUE(comparer({better, {MOVE_NONE, 10}, NO_PIECE_TYPE}, {worse, {MOVE_NONE, 0}, NO_PIECE_TYPE}));
  EXPECT_TRUE(comparer({better, {MOVE_NONE, 0}, NO_PIECE_TYPE}, {better, {MOVE_NONE, 1}, NO_PIECE_TYPE}));
}

TEST(MoveResultComparerTest, CompareSearchResultFields) {
  const MoveResultComparer or_comparer{HAND_ZERO, NodeType::kOrNode};
  const MoveResultComparer and_comparer{HAND_ZERO, NodeType::kAndNode};
  const auto u1 = tt::SearchResult::MakeFirstVisit(33, 4);
  const auto u2 = tt::SearchResult::MakeFirstVisit(26, 4);
  const auto u3 = tt::SearchResult::MakeFirstVisit(33, 5);
  const auto u5 = tt::SearchResult::MakeFirstVisit(33, 4, MateLen{5});
  const auto u6 = tt::SearchResult::MakeFirstVisit(33, 4, MateLen{6});
  const auto f1 = tt::SearchResult::MakeDisproven(MakeHand<PAWN, SILVER>());
  const auto f2 = tt::SearchResult::MakeRepetition(MakeHand<PAWN, SILVER>(), 0);
  const auto f4 = tt::SearchResult::MakeProven(MakeHand<PAWN, SILVER>(), MateLen{334}, 1);
  const auto f5 = tt::SearchResult::MakeProven(MakeHand<PAWN, SILVER>(), MateLen{335}, 1);

  EXPECT_TRUE(or_comparer(Wrap(u2), Wrap(u1)));
  EXPECT_FALSE(or_comparer(Wrap(u1), Wrap(u2)));
  EXPECT_TRUE(or_comparer(Wrap(u1), Wrap(u3)));
  EXPECT_FALSE(or_comparer(Wrap(u3), Wrap(u1)));
  EXPECT_TRUE(and_comparer(Wrap(u1), Wrap(u3)));
  EXPECT_FALSE(and_comparer(Wrap(u3), Wrap(u1)));
  EXPECT_TRUE(and_comparer(Wrap(u2), Wrap(u1)));
  EXPECT_FALSE(and_comparer(Wrap(u1), Wrap(u2)));
  EXPECT_TRUE(or_comparer(Wrap(u5), Wrap(u6)));
  EXPECT_FALSE(or_comparer(Wrap(u6), Wrap(u5)));
  EXPECT_TRUE(and_comparer(Wrap(u5), Wrap(u6)));
  EXPECT_FALSE(and_comparer(Wrap(u6), Wrap(u5)));

  EXPECT_FALSE(or_comparer(Wrap(f1), Wrap(f2)));
  EXPECT_TRUE(or_comparer(Wrap(f2), Wrap(f1)));

  EXPECT_FALSE(or_comparer(Wrap(u1), Wrap(u1)));
  EXPECT_FALSE(or_comparer(Wrap(f1), Wrap(f1)));

  EXPECT_TRUE(or_comparer(Wrap(f4), Wrap(f5)));
  EXPECT_FALSE(or_comparer(Wrap(f5), Wrap(f4)));
  EXPECT_FALSE(and_comparer(Wrap(f4), Wrap(f5)));
  EXPECT_TRUE(and_comparer(Wrap(f5), Wrap(f4)));
}

// 比較キー（φ・δ・詰み手数・駒余り・千日手開始・searched_len）が同率のとき、最終的な順序は指し手評価値だけで決まる。
TEST(MoveResultComparerTest, TiedResultsAreOrderedByMoveValueOnly) {
  const auto hand = MakeHand<PAWN, SILVER>();
  const tt::SearchResult results[] = {
      tt::SearchResult::MakeFirstVisit(33, 4),
      tt::SearchResult::MakeUnknown(33, 4, MateLen{5}),
      tt::SearchResult::MakeDisproven(hand),
      tt::SearchResult::MakeRepetition(hand, 3),
      tt::SearchResult::MakeProven(hand, MateLen{334}, 1),
  };
  for (const NodeType type : {NodeType::kOrNode, NodeType::kAndNode}) {
    const MoveResultComparer comparer{HAND_ZERO, type};
    for (const auto& result : results) {
      // 同一の結果でも、別々に作った同値の結果でも、指し手評価値が小さい側が先になる。
      const auto same = result;
      EXPECT_TRUE(comparer(Wrap(result, 0), Wrap(same, 1)));
      EXPECT_FALSE(comparer(Wrap(result, 1), Wrap(same, 0)));
      EXPECT_FALSE(comparer(Wrap(result, 1), Wrap(same, 1)));
    }
  }
}

TEST(MoveResultComparerTest, MakeMoveResultUsesNode) {
  TestNode n{"4k4/3l5/3PP4/9/9/9/9/9/9 b L2r2b4g4s4n2l16p 1", NodeType::kOrNode};
  const auto result = tt::SearchResult::MakeFirstVisit(2, 4);
  const ExtMove move{make_move_promote(SQ_63, SQ_62, B_PAWN), 42};

  const MoveResult move_result = MakeMoveResult(*n, result, move);

  EXPECT_EQ(move_result.move.move, move.move);
  EXPECT_EQ(move_result.move.value, move.value);
  EXPECT_EQ(move_result.captured_piece, LANCE);
}

}  // namespace
}  // namespace komori::search
