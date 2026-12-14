#include "komori/shogi/moves.hpp"

#include <string>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/shogi/obvious_final.hpp"
#include "test_lib.hpp"

namespace komori {
namespace {

Move ToMove(const Position& pos, const std::string& move) {
  const Move parsed = USI::to_move(pos, move);
  EXPECT_NE(parsed, MOVE_NONE) << move;
  return parsed;
}

void ExpectOnePlyMateAfter(Node& n, Move move) {
  ASSERT_TRUE(n.Pos().gives_check(move));

  const auto move_scope = n.DoMoveScoped<kSkipRepetitionJudge>(move);
  EXPECT_EQ(n.GetNodeType(), NodeType::kAndNode);
  EXPECT_TRUE(n.Pos().in_check());
  EXPECT_EQ(MoveList<LEGAL_ALL>(n.Pos()).size(), 0);
}

}  // namespace

TEST(MovesTest, BlockingMove) {
  TestNode n{"+R7k/6bp1/9/9/9/9/9/9/9 w rb4g4s4n4l17p 1", NodeType::kAndNode};
  EXPECT_TRUE(IsInterposition(*n, make_move_drop(LANCE, SQ_21, WHITE)));
  EXPECT_TRUE(IsInterposition(*n, make_move(SQ_32, SQ_41, W_BISHOP)));
  EXPECT_FALSE(IsInterposition(*n, make_move(SQ_11, SQ_12, W_KING)));
}

TEST(MovesTest, PromotionIsPreferredOnlyForSameFromAndTo) {
  const Move promote = make_move_promote(SQ_91, SQ_93, B_ROOK);
  const Move unpromote = make_move(SQ_91, SQ_93, B_ROOK);
  const Move other_to = make_move(SQ_91, SQ_92, B_ROOK);
  const Move other_from = make_move(SQ_71, SQ_73, B_ROOK);
  const Move drop = make_move_drop(PAWN, SQ_93, BLACK);

  EXPECT_TRUE(IsPromotionOverNonPromotion(promote, unpromote));
  EXPECT_FALSE(IsPromotionOverNonPromotion(unpromote, promote));
  EXPECT_FALSE(IsPromotionOverNonPromotion(promote, promote));
  EXPECT_FALSE(IsPromotionOverNonPromotion(promote, other_to));
  EXPECT_FALSE(IsPromotionOverNonPromotion(promote, other_from));
  EXPECT_FALSE(IsPromotionOverNonPromotion(promote, drop));

  EXPECT_TRUE(PreferMoveTieBreak(promote, unpromote));
  EXPECT_FALSE(PreferMoveTieBreak(unpromote, promote));
  // 成・不成の組でなければ手の値の昇順になる。
  EXPECT_EQ(PreferMoveTieBreak(other_to, unpromote), other_to < unpromote);
  EXPECT_EQ(PreferMoveTieBreak(unpromote, other_to), unpromote < other_to);
  EXPECT_FALSE(PreferMoveTieBreak(unpromote, unpromote));
}

TEST(MovesTest, TryGetCheckerSquare) {
  // single checker (long effect)
  TestNode n1{"+R7k/6bp1/9/9/9/9/9/9/9 w rb4g4s4n4l17p 1", NodeType::kAndNode};
  EXPECT_EQ(TryGetCheckerSquare(*n1), SQ_91);

  // single checker (short effect)
  TestNode n2{"8k/8P/9/9/9/9/9/9/9 w 2r2b4g4s4n4l17p 1", NodeType::kAndNode};
  EXPECT_EQ(TryGetCheckerSquare(*n2), SQ_12);

  // double check
  TestNode n3{"+R7k/9/6B2/9/9/9/9/9/9 w rb4g4s4n4l18p 1", NodeType::kAndNode};
  EXPECT_FALSE(TryGetCheckerSquare(*n3).has_value());
}

TEST(CheckMate1PlyTest, Mate) {
  ::TestNode n{"4k4/9/4P4/9/9/9/9/9/9 b 2R2B4G4S4N4L17P 1", NodeType::kOrNode};

  const auto [best_move, proof_hand] = komori::CheckMate1Ply(n->Pos());
  EXPECT_EQ(best_move, make_move_drop(GOLD, SQ_52, BLACK));
  EXPECT_EQ(proof_hand, (MakeHand<GOLD>()));
}

TEST(CheckObviousFinalAfterTest, FindsProofHand) {
  ::TestNode n{"5k3/9/4P4/9/9/9/9/9/9 w 2R2B4G4S4N4L17P 1", NodeType::kAndNode};

  const Move move = ToMove(n->Pos(), "4a5a");
  const auto result = CheckObviousFinalAfter(*n, move, LookupMode::kRelaxed);

  ASSERT_TRUE(result.has_value());
  EXPECT_EQ(result->proof_hand, (MakeHand<GOLD>()));
}

TEST(CheckMate1PlyTest, NoMateReturnsNone) {
  for (const char* sfen : {"4k4/9/4P4/9/9/9/9/9/9 b S2r2b4g3s4n4l17p 1",         // 王手がかかっている
                           "4k4/9/4P4/9/9/9/9/4p4/4K4 b G2r2b3g4s4n4l16p 1"}) {  // 詰みなし
    SCOPED_TRACE(sfen);
    ::TestNode n{sfen, NodeType::kOrNode};

    const auto [best_move, proof_hand] = komori::CheckMate1Ply(n->Pos());
    EXPECT_EQ(best_move, MOVE_NONE);
    EXPECT_EQ(proof_hand, komori::kInvalidHand);
  }
}

TEST(Mate1PlyForPvTest, PrefersDropOverNonCapture) {
  ::TestNode n{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};

  const Move best_move = Mate::mate_1ply_for_pv(n->Pos());

  ASSERT_NE(best_move, MOVE_NONE);
  EXPECT_TRUE(is_drop(best_move));
  ExpectOnePlyMateAfter(*n, best_move);
}

TEST(Mate1PlyForPvTest, PrefersExpectedMove) {
  struct Case {
    const char* name;
    const char* sfen;
    const char* expected;
  };
  for (const Case& c : {Case{"NonCaptureOverCapture", "8k/8p/7G+P/7r1/9/9/9/9/9 b r2b3g4s4n4l16p 1", "1c2b"},
                        Case{"Promotion", "6BNk/6B1N/6S2/9/9/9/9/9/K7R b - 1", "3c2b+"},
                        Case{"HigherValueCapture", "7rk/6G1p/5B1G1/9/9/9/9/9/K7R b - 1", "3b2a"}}) {
    SCOPED_TRACE(c.name);
    ::TestNode n{c.sfen, NodeType::kOrNode};
    const Move expected_move = ToMove(n->Pos(), c.expected);

    const Move best_move = Mate::mate_1ply_for_pv(n->Pos());

    EXPECT_EQ(best_move, expected_move);
    ExpectOnePlyMateAfter(*n, best_move);
  }
}

TEST(Mate1PlyForPvTest, NoCheckmate) {
  ::TestNode n{"4k4/9/9/9/9/9/9/9/4K4 b G 1", NodeType::kOrNode};

  EXPECT_EQ(Mate::mate_1ply_for_pv(n->Pos()), MOVE_NONE);
}

}  // namespace komori
