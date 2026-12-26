#include "komori/shogi/move_picker.hpp"

#include <algorithm>
#include <set>

#include <gtest/gtest.h>
#include <thread.h>

#include "komori/shogi/typedefs.hpp"
#include "test_lib.hpp"

namespace komori {
namespace {
std::set<Move> ToSet(const MovePicker& mp) {
  std::set<Move> moves;
  for (const auto& m : mp) {
    moves.insert(m.move);
  }
  return moves;
}
}  // namespace

TEST(MovePickerTest, OrNode_Normal) {
  ::TestNode n{"4k4/9/9/9/9/9/9/9/9 b P2r2b4g4s4n4l17p 1", NodeType::kOrNode};
  const auto& mp = n.MovePicker();

  EXPECT_EQ(mp.size(), 1);
  EXPECT_FALSE(mp.empty());
  const auto move = mp[0];
  EXPECT_EQ(move, make_move_drop(PAWN, SQ_52, BLACK));
}

TEST(MovePickerTest, OrNode_Max) {
  ::TestNode n{"+B7+B/7R1/2R6/9/3Sk1G2/6G2/3+PS1+P2/9/4L1N1K b GSNLPgs2n2l15p 1", NodeType::kOrNode};
  const auto& mp = n.MovePicker();

  EXPECT_LE(mp.size(), komori::kMaxMovesPerNode);
}

TEST(MovePickerTest, OrNode_InCheck) {
  ::TestNode n{"4k4/3s5/3PK4/9/9/9/9/9/9 b P2r2b4g3s4n4l16p 1", NodeType::kOrNode};
  const auto& mp = n.MovePicker();

  EXPECT_EQ(mp.size(), 1);
  EXPECT_FALSE(mp.empty());
  const auto move = mp[0];
  EXPECT_EQ(move, make_move_promote(SQ_63, SQ_62, B_PAWN));
}

TEST(MovePickerTest, OrNode_Empty) {
  ::TestNode n{"lnsgkgsnl/1r5b1/ppppppppp/9/9/9/PPPPPPPPP/1B5R1/LNSGKGSNL b - 1", NodeType::kOrNode};
  const auto& mp = n.MovePicker();

  EXPECT_EQ(mp.size(), 0);
  EXPECT_TRUE(mp.empty());
}

TEST(MovePickerTest, AndNode) {
  ::TestNode n{"4k4/4+P4/9/9/9/9/9/9/9 w P2r2b4g4s4n4l16p 1", NodeType::kAndNode};
  const auto& mp = n.MovePicker();

  EXPECT_EQ(mp.size(), 1);
  EXPECT_FALSE(mp.empty());
  const auto move = mp[0];
  EXPECT_EQ(move, make_move(SQ_51, SQ_52, W_KING));
}

TEST(MovePickerTest, AndNode_Max) {
  ::TestNode n{"9/+PSSSB+P+P2/r7K/+P+P+P+P+P+P+P+P+P/1NNN5/9/9/9/9 b RBGSNLP3g3l5p 1", NodeType::kAndNode};
  const auto& mp = n.MovePicker();

  EXPECT_LE(mp.size(), komori::kMaxMovesPerNode);
}

TEST(MovePickerSymmetryTest, MirrorMove_Drop) {
  EXPECT_EQ(detail::MirrorMove(make_move_drop(GOLD, SQ_64, BLACK)), make_move_drop(GOLD, SQ_44, BLACK));
  EXPECT_EQ(detail::MirrorMove(make_move_drop(PAWN, SQ_52, WHITE)), make_move_drop(PAWN, SQ_52, WHITE));
}

TEST(MovePickerSymmetryTest, MirrorMove_Board) {
  EXPECT_EQ(detail::MirrorMove(make_move(SQ_77, SQ_76, B_PAWN)), make_move(SQ_37, SQ_36, B_PAWN));
  EXPECT_EQ(detail::MirrorMove(make_move_promote(SQ_63, SQ_62, B_PAWN)), make_move_promote(SQ_43, SQ_42, B_PAWN));
  EXPECT_EQ(detail::MirrorMove(make_move(SQ_41, SQ_52, W_KING)), make_move(SQ_61, SQ_52, W_KING));
}

TEST(MovePickerSymmetryTest, IsMirrorDuplicate) {
  // 目的地が6〜9筋の手を落とす
  EXPECT_FALSE(detail::IsMirrorDuplicate(make_move_drop(GOLD, SQ_44, BLACK)));
  EXPECT_FALSE(detail::IsMirrorDuplicate(make_move_drop(GOLD, SQ_52, BLACK)));
  EXPECT_TRUE(detail::IsMirrorDuplicate(make_move_drop(GOLD, SQ_62, BLACK)));
  EXPECT_TRUE(detail::IsMirrorDuplicate(make_move(SQ_77, SQ_76, B_PAWN)));
  // 同じ筋（5筋）へ向かう手は、移動元の筋で片側を選ぶ。
  EXPECT_FALSE(detail::IsMirrorDuplicate(make_move(SQ_41, SQ_52, W_KING)));
  EXPECT_TRUE(detail::IsMirrorDuplicate(make_move(SQ_61, SQ_52, W_KING)));
  // 5筋の中で完結する手は自己対称。
  EXPECT_FALSE(detail::IsMirrorDuplicate(make_move(SQ_51, SQ_52, W_KING)));
}

TEST(MovePickerSymmetryTest, IsMirrorSymmetric) {
  ::TestNode sym{"4k4/9/9/9/9/9/9/9/9 b G2r2b3g4s4n4l18p 1", NodeType::kOrNode};
  EXPECT_TRUE(detail::IsMirrorSymmetric(sym.Pos()));
  ::TestNode asym{"3k5/9/9/9/9/9/9/9/9 b G2r2b3g4s4n4l18p 1", NodeType::kOrNode};
  EXPECT_FALSE(detail::IsMirrorSymmetric(asym.Pos()));
  // 筋は鏡映でも駒種が違えば非対称
  ::TestNode other_piece{"4k4/3g1G3/9/9/9/9/9/9/9 b G2r2b2g4s4n4l18p 1", NodeType::kOrNode};
  EXPECT_FALSE(detail::IsMirrorSymmetric(other_piece.Pos()));
}

TEST(MovePickerSymmetryTest, BareKing_OrNode_KeepsOneSideOfMirrorPairs) {
  static_assert(detail::kSymmetryPruningMaxPieces >= 1, "bare king must be covered");
  ::TestNode n{"4k4/9/9/9/9/9/9/9/9 b G2r2b3g4s4n4l18p 1", NodeType::kOrNode};
  const auto moves = ToSet(n.MovePicker());
  // 5a の玉に対する金打ち 5 通りのうち、6筋の 2 通りを除く
  const std::set<Move> expected{make_move_drop(GOLD, SQ_41, BLACK), make_move_drop(GOLD, SQ_42, BLACK),
                                make_move_drop(GOLD, SQ_52, BLACK)};
  EXPECT_EQ(moves, expected);
}

TEST(MovePickerSymmetryTest, KeepRootMirrorMoves_KeepsBothSidesAtRootOnly) {
  ::TestNode base{"4k4/9/9/9/9/9/9/9/9 b G2r2b3g4s4n4l18p 1", NodeType::kOrNode};
  Position& pos = base.Pos();
  Node root{pos, NodeType::kOrNode};
  root.KeepRootMirrorMoves();
  EXPECT_EQ(MovePicker{root}.size(), 5U);

  Node deeper{pos, NodeType::kOrNode, 0, 1};
  deeper.KeepRootMirrorMoves();
  EXPECT_EQ(MovePicker{deeper}.size(), 3U);
}

TEST(MovePickerSymmetryTest, BareKing_BeyondDepthLimit_IsNotPruned) {
  ::TestNode base{"4k4/9/9/9/9/9/9/9/9 b G2r2b3g4s4n4l18p 1", NodeType::kOrNode};
  Position& pos = base.Pos();
  const Node deep{pos, NodeType::kOrNode, 0, detail::kSymmetryPruningMaxDepth + 1};
  EXPECT_EQ(MovePicker{deep}.size(), 5U);
}

TEST(MovePickerSymmetryTest, BareKing_Asymmetric_IsNotPruned) {
  ::TestNode n{"5k3/9/9/9/9/9/9/9/9 b G2r2b3g4s4n4l18p 1", NodeType::kOrNode};
  const auto moves = ToSet(n.MovePicker());
  // 4a の玉への王手は金打ち 5 通りで、鏡映の関係にある手も残す
  const std::set<Move> expected{make_move_drop(GOLD, SQ_31, BLACK), make_move_drop(GOLD, SQ_51, BLACK),
                                make_move_drop(GOLD, SQ_42, BLACK), make_move_drop(GOLD, SQ_32, BLACK),
                                make_move_drop(GOLD, SQ_52, BLACK)};
  EXPECT_EQ(moves, expected);
}

TEST(MovePickerSymmetryTest, BareKing_NoMirrorPairRemains) {
  ::TestNode n{"4k4/9/9/9/9/9/9/9/9 b 2RB2G2S2N2L3Pb2g2s2n2l15p 1", NodeType::kOrNode};
  const auto kept = ToSet(n.MovePicker());
  ASSERT_FALSE(kept.empty());
  for (const auto m : kept) {
    EXPECT_FALSE(detail::IsMirrorDuplicate(m));
    const auto mirrored = detail::MirrorMove(m);
    if (mirrored != m) {
      EXPECT_EQ(kept.count(mirrored), 0u) << "mirror pair must keep one side only";
    }
  }
}

TEST(MovePickerSymmetryTest, PieceCountThreshold) {
  // 玉 + 歩9 + 金2 = 12 枚（しきい値ちょうど）は対称手の片側を除く。1 枚足して 13 枚にすると判定しない。
  static_assert(detail::kSymmetryPruningMaxPieces == 12, "update the sfen below when the threshold changes");
  ::TestNode at_limit{"4k4/9/9/9/9/9/PPPPPPPPP/1G5G1/9 b G2r2b2g4s4n4l9p 1", NodeType::kOrNode};
  ASSERT_EQ(at_limit.Pos().pieces().pop_count(), 12);
  const auto pruned = ToSet(at_limit.MovePicker());
  EXPECT_EQ(pruned.count(make_move_drop(GOLD, SQ_61, BLACK)), 0u);
  EXPECT_EQ(pruned.count(make_move_drop(GOLD, SQ_41, BLACK)), 1u);

  ::TestNode over_limit{"4k4/9/9/9/9/9/PPPPPPPPP/1G5G1/L7L b G2r2b2g4s3n2l9p 1", NodeType::kOrNode};
  ASSERT_EQ(over_limit.Pos().pieces().pop_count(), 14);
  const auto unpruned = ToSet(over_limit.MovePicker());
  EXPECT_EQ(unpruned.count(make_move_drop(GOLD, SQ_61, BLACK)), 1u);
  EXPECT_EQ(unpruned.count(make_move_drop(GOLD, SQ_41, BLACK)), 1u);
}
}  // namespace komori
