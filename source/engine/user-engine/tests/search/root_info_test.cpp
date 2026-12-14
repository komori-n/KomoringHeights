#include "komori/search/report/root_info.hpp"

#include <array>

#include <gtest/gtest.h>

#include "test_lib.hpp"

namespace komori::search {
TEST(RootMovesTest, SameLengthCandidateRequiresExactAuditOrValidReceipt) {
  const Move first = make_move(SQ_77, SQ_76, B_PAWN);
  const Move second = make_move(SQ_33, SQ_34, W_PAWN);
  const Move third = make_move(SQ_76, SQ_75, B_PAWN);
  const Move alternate = make_move(SQ_22, SQ_33, W_BISHOP);
  const MovesFromRoot candidate{first, second, third};
  const MovesFromRoot exact{first, second, third};
  const MovesFromRoot changed{first, second, alternate};
  const MovesFromRoot reordered{first, third, second};
  const MovesFromRoot shorter{first, second};
  const MovesFromRoot longer{first, second, third, alternate};
  const MovesFromRoot empty{};
  EXPECT_TRUE(RootPvAuditAllows(candidate, 3, true, false, exact));
  EXPECT_FALSE(RootPvAuditAllows(candidate, 3, false, false, exact));
  EXPECT_FALSE(RootPvAuditAllows(candidate, 3, true, false, changed));
  EXPECT_FALSE(RootPvAuditAllows(candidate, 3, true, false, reordered));
  EXPECT_FALSE(RootPvAuditAllows(candidate, 3, true, false, shorter));
  EXPECT_FALSE(RootPvAuditAllows(candidate, 3, true, false, longer));
  EXPECT_FALSE(RootPvAuditAllows(candidate, 3, true, false, empty));
  EXPECT_TRUE(RootPvAuditAllows(candidate, 3, true, true, empty));
  EXPECT_TRUE(RootPvAuditAllows(shorter, 3, false, false, empty));
  EXPECT_FALSE(RootPvAuditAllows(longer, 3, true, false, longer));
  EXPECT_FALSE(RootPvAuditAllows(empty, 3, true, false, empty));
}

TEST(RootMovesTest, NewSearch) {
  ::TestNode n{"4k4/9/9/9/9/9/9/9/9 b P2r2b4g4s4n4l17p 1", NodeType::kOrNode};

  RootMoves rm;
  MovePicker mp(*n);
  rm.NewSearch(ToSpan(mp));

  EXPECT_EQ(rm.Size(), mp.size());
  for (RootMoveIndex i = 0; i < mp.size(); ++i) {
    EXPECT_EQ(rm[i].FirstMove(), mp[i].move);
  }
}

TEST(RootMovesTest, Visit) {
  RootMoveInfo rm{make_move(SQ_77, SQ_76, B_PAWN)};

  rm.Visit(6);
  EXPECT_EQ(rm.GetDepth(), 6);
  EXPECT_EQ(rm.GetSeldepth(), 6);

  rm.Visit(4);
  EXPECT_EQ(rm.GetDepth(), 4);
  EXPECT_EQ(rm.GetSeldepth(), 6);
}

TEST(RootMovesTest, UpdatesCurrentPvByDepth) {
  const Move first = make_move(SQ_77, SQ_76, B_PAWN);
  const Move second = make_move(SQ_33, SQ_34, W_PAWN);
  const Move third = make_move(SQ_76, SQ_75, B_PAWN);
  const Move alternate = make_move(SQ_22, SQ_33, W_BISHOP);
  RootMoveInfo rm{first};

  rm.UpdatePv(first, 1);
  rm.UpdatePv(second, 2);
  rm.UpdatePv(third, 3);
  EXPECT_EQ(rm.GetPV().size(), 3U);
  EXPECT_EQ(rm.GetPV().back(), third);

  rm.UpdatePv(alternate, 2);
  EXPECT_EQ(rm.GetPV().size(), 2U);
  EXPECT_EQ(rm.GetPV().back(), alternate);
}

TEST(RootMovesTest, SyncsNonContiguousPv) {
  const Move first = make_move(SQ_77, SQ_76, B_PAWN);
  const Move second = make_move(SQ_33, SQ_34, W_PAWN);
  const Move third = make_move(SQ_76, SQ_75, B_PAWN);
  const Move fourth = make_move(SQ_34, SQ_35, W_PAWN);
  const Move fifth = make_move(SQ_75, SQ_74, B_PAWN);
  const Move sixth = make_move(SQ_35, SQ_36, W_PAWN);
  const MovesFromRoot pv{first, second, third, fourth, fifth, sixth};
  RootMoveInfo rm{first};

  rm.UpdatePv(first, 1);
  rm.SyncPv(ToView(pv));

  ASSERT_EQ(rm.GetPV().size(), pv.size());
  for (std::uint32_t i = 0; i < pv.size(); ++i) {
    EXPECT_EQ(rm.GetPV()[i], pv[i]);
  }
}

TEST(RootMovesTest, FreezePreventsFurtherUpdates) {
  const Move first = make_move(SQ_77, SQ_76, B_PAWN);
  const Move second = make_move(SQ_33, SQ_34, W_PAWN);
  const Move ignored = make_move(SQ_76, SQ_75, B_PAWN);
  RootMoveInfo rm{first};
  MovesFromRoot frozen_pv{first, second};
  const auto frozen_result = tt::SearchResult::MakeUnknown(1, 2);

  rm.Freeze(ToView(frozen_pv), frozen_result);
  rm.UpdatePv(ignored, 3);
  rm.UpdateResult(tt::SearchResult::MakeUnknown(4, 5));

  EXPECT_EQ(rm.GetPV().size(), frozen_pv.size());
  EXPECT_EQ(rm.GetPV().back(), second);
  ASSERT_TRUE(rm.GetResult().has_value());
  EXPECT_EQ(rm.GetResult()->Pn(), frozen_result.Pn());
  EXPECT_EQ(rm.GetResult()->Dn(), frozen_result.Dn());
}

TEST(RootMovesTest, ReusesPvCapacityAtMaxDepth) {
  const Move first = make_move(SQ_77, SQ_76, B_PAWN);
  const std::array<ExtMove, 1> moves{{{first, 0}}};
  RootMoves rm;
  rm.NewSearch(moves);

  for (Depth depth = 2; depth <= kMaxDepthFromRoot; ++depth) {
    rm[0].UpdatePv(MOVE_NULL, depth);
  }

  MovesFromRoot pv{first};
  for (std::uint32_t i = 1; i < kMaxDepthFromRoot; ++i) {
    pv.Emplace(MOVE_NULL);
  }
  EXPECT_EQ(rm[0].GetPV().size(), kMaxDepthFromRoot);
  const auto pv_capacity = rm[0].GetPV().capacity();
  rm[0].Freeze(ToView(pv), tt::SearchResult::MakeUnknown(1, 2));

  rm.NewSearch(moves);
  EXPECT_EQ(rm[0].GetPV().capacity(), pv_capacity);
  EXPECT_EQ(rm[0].GetPV().size(), 1U);
  EXPECT_FALSE(rm[0].GetResult().has_value());

  rm[0].UpdatePv(first, 1);
  for (Depth depth = 2; depth <= kMaxDepthFromRoot; ++depth) {
    rm[0].UpdatePv(MOVE_NULL, depth);
  }
  EXPECT_EQ(rm[0].GetPV().capacity(), pv_capacity);
  EXPECT_EQ(rm[0].GetPV().size(), kMaxDepthFromRoot);
}

TEST(RootMovesTest, HandlesZeroAndMaxCandidates) {
  std::array<ExtMove, kMaxMovesPerNode> moves{};
  for (std::uint32_t i = 0; i < kMaxMovesPerNode; ++i) {
    moves[i] = ExtMove{static_cast<Move>(i + 1), 0};
  }

  RootMoves rm;
  rm.NewSearch(moves);
  EXPECT_EQ(rm.Size(), kMaxMovesPerNode);
  EXPECT_EQ(static_cast<std::uint32_t>(std::distance(rm.begin(), rm.end())), kMaxMovesPerNode);

  rm.NewSearch({});
  EXPECT_EQ(rm.Size(), 0U);
  EXPECT_EQ(rm.begin(), rm.end());
  EXPECT_FALSE(rm.GetIndex(moves.front().move).has_value());

  rm.NewSearch(moves);
  EXPECT_EQ(rm.Size(), kMaxMovesPerNode);
  EXPECT_EQ(rm[kMaxMovesPerNode - 1].FirstMove(), moves.back().move);
}

TEST(RootMovesTest, RangeFor) {
  ::TestNode n{"4k4/9/9/9/9/9/9/9/9 b P2r2b4g4s4n4l17p 1", NodeType::kOrNode};

  RootMoves rm;
  MovePicker mp(*n);
  rm.NewSearch(ToSpan(mp));

  RootMoveIndex idx = 0;
  for (const auto& info : rm) {
    EXPECT_EQ(info.FirstMove(), mp[idx].move);
    ++idx;
  }
  EXPECT_EQ(idx, mp.size());
}

TEST(RootMovesTest, GetIndex) {
  const std::array<ExtMove, 3> moves{{
      {make_move(SQ_77, SQ_76, B_PAWN), 0},
      {make_move(SQ_27, SQ_26, B_PAWN), 0},
      {make_move(SQ_37, SQ_36, B_PAWN), 0},
  }};

  RootMoves rm;
  rm.NewSearch(moves);
  const auto first = rm.GetIndex(moves[0].move);
  const auto middle = rm.GetIndex(moves[1].move);
  const auto last = rm.GetIndex(moves[2].move);

  ASSERT_TRUE(first.has_value());
  EXPECT_EQ(*first, 0U);
  ASSERT_TRUE(middle.has_value());
  EXPECT_EQ(*middle, 1U);
  ASSERT_TRUE(last.has_value());
  EXPECT_EQ(*last, 2U);
  EXPECT_FALSE(rm.GetIndex(MOVE_NONE).has_value());
}

TEST(RootMovesTest, GetIndexFromEmptyMoves) {
  RootMoves rm;

  EXPECT_FALSE(rm.GetIndex(MOVE_NONE).has_value());
}

TEST(RootMovesTest, RemoveMoves) {
  const std::array<ExtMove, 3> moves{{
      {make_move(SQ_77, SQ_76, B_PAWN), 0},
      {make_move(SQ_27, SQ_26, B_PAWN), 0},
      {make_move(SQ_37, SQ_36, B_PAWN), 0},
  }};
  const std::array<Move, 2> removed{{moves[0].move, moves[2].move}};

  RootMoves rm;
  rm.NewSearch(moves);
  rm.RemoveMoves(removed);

  ASSERT_EQ(rm.Size(), 1U);
  EXPECT_EQ(rm[0].FirstMove(), moves[1].move);
  EXPECT_FALSE(rm.GetIndex(moves[0].move).has_value());
  EXPECT_FALSE(rm.GetIndex(moves[2].move).has_value());
}
}  // namespace komori::search
