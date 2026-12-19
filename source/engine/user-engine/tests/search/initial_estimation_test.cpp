#define USE_DFPN_PLUS
#include "komori/search/expansion/initial_estimation.hpp"

#include <array>
#include <memory>
#include <string>

#include <gtest/gtest.h>

#include "komori/search/params/evaluation_parameters.hpp"
#include "komori/shogi/typedefs.hpp"
#include "test_lib.hpp"

namespace komori::search {

class InitialEstimationTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(LoadEvaluationParametersFromFile(""));
    InitEvaluationParameters(0);
  }
};

TEST_F(InitialEstimationTest, InitialOrNode) {
  TestNode n{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};

  EXPECT_EQ(InitialPnDn(*n, make_move_promote(SQ_43, SQ_42, B_PAWN)).first, 5 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move_promote(SQ_43, SQ_42, B_PAWN)).second, 2 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_53, SQ_52, B_PAWN)).first, 6 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_53, SQ_52, B_PAWN)).second, 2 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move_drop(LANCE, SQ_52, BLACK)).first, 2 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move_drop(LANCE, SQ_52, BLACK)).second, 4 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_74, SQ_71, B_ROOK)).first, 4 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_74, SQ_71, B_ROOK)).second, 2 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_34, SQ_31, B_ROOK)).first, 2 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_34, SQ_31, B_ROOK)).second, 4 * kPnDnStep);
}

TEST_F(InitialEstimationTest, InitialOrNodeContestedSquare) {
  // 52 には玉方の玉と金2枚、攻方の飛と香と打つ金の3つが利く。
  TestNode n{"3gkg3/1R7/9/9/9/9/9/9/4L4 b Gr2bg4s4n3l18p 1", NodeType::kOrNode};

  EXPECT_EQ(InitialPnDn(*n, make_move_drop(GOLD, SQ_52, BLACK)).first, 9 * kPnDnStep / 2);
  EXPECT_EQ(InitialPnDn(*n, make_move_drop(GOLD, SQ_52, BLACK)).second, 2 * kPnDnStep);
}

TEST_F(InitialEstimationTest, InitialAndNode) {
  TestNode n{"4k4/3s1s3/1r7/3NLN3/4g4/9/9/9/9 w r2b3g2s2n3l18p 1", NodeType::kAndNode};

  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_55, SQ_54, W_GOLD)).first, 4 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_55, SQ_54, W_GOLD)).second, 2 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_51, SQ_41, W_KING)).first, 2 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_51, SQ_41, W_KING)).second, 3 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_83, SQ_53, W_ROOK)).first, 4 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move(SQ_83, SQ_53, W_ROOK)).second, 2 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move_drop(PAWN, SQ_52, WHITE)).first, 2 * kPnDnStep);
  EXPECT_EQ(InitialPnDn(*n, make_move_drop(PAWN, SQ_52, WHITE)).second, 4 * kPnDnStep);
}

TEST_F(InitialEstimationTest, InitialAttackCachePreservesResultsAcrossDestinations) {
  TestNode n{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};
  detail::InitialAttackCache cache{n->Pos()};
  const std::array moves{make_move(SQ_53, SQ_52, B_PAWN), make_move_drop(LANCE, SQ_52, BLACK),
                         make_move_promote(SQ_43, SQ_42, B_PAWN), make_move_drop(LANCE, SQ_52, BLACK)};
  for (const auto move : moves) {
    EXPECT_EQ(InitialPnDn(*n, move, &cache), InitialPnDn(*n, move));
  }
}

TEST_F(InitialEstimationTest, InitialAttackCachePreservesAndNodeResults) {
  TestNode n{"4k4/3s1s3/1r7/3NLN3/4g4/9/9/9/9 w r2b3g2s2n3l18p 1", NodeType::kAndNode};
  detail::InitialAttackCache cache{n->Pos()};
  const std::array moves{make_move_drop(PAWN, SQ_52, WHITE), make_move_drop(LANCE, SQ_52, WHITE),
                         make_move(SQ_83, SQ_53, W_ROOK), make_move(SQ_51, SQ_41, W_KING),
                         make_move_drop(PAWN, SQ_52, WHITE)};
  for (const auto move : moves) {
    EXPECT_EQ(InitialPnDn(*n, move, &cache), InitialPnDn(*n, move));
  }
}

TEST_F(InitialEstimationTest, InitialAttackCacheHandlesEverySquareAndSeparatePositions) {
  TestNode first{"2p1k1g2/1s3p1s1/4PP3/2R1L1R2/9/9/9/9/9 b L2b3g2s4n2l14p 1", NodeType::kOrNode};
  TestNode second{"4k4/3s1s3/1r7/3NLN3/4g4/9/9/9/9 w r2b3g2s2n3l18p 1", NodeType::kAndNode};
  for (const auto* position : {&first->Pos(), &second->Pos()}) {
    detail::InitialAttackCache cache{*position};
    for (int pass = 0; pass < 2; ++pass) {
      for (int i = 0; i < SQ_NB; ++i) {
        const auto square = static_cast<Square>(pass == 0 ? i : SQ_NB - 1 - i);
        const auto actual = cache.Get(*position, square);
        EXPECT_EQ(actual[BLACK], (position->attackers_to(square) & position->pieces(BLACK)).pop_count());
        EXPECT_EQ(actual[WHITE], (position->attackers_to(square) & position->pieces(WHITE)).pop_count());
      }
    }
  }
}

TEST_F(InitialEstimationTest, EvaluateRoughlyUsesMovePieceAndExplicitState) {
  const auto evaluate = [](Color us, Square king_sq, Move move) { return EvaluateRoughly(us, king_sq, move); };

  EXPECT_EQ(evaluate(BLACK, SQ_59, make_move_drop(PAWN, SQ_52, BLACK)),
            -detail::tl_pt_values[PAWN] + dist(SQ_59, SQ_52) * detail::kEvaluateRoughlyDistanceWeight);
  EXPECT_EQ(evaluate(WHITE, SQ_51, make_move_drop(SILVER, SQ_52, WHITE)),
            -detail::tl_pt_values[SILVER] + dist(SQ_51, SQ_52) * detail::kEvaluateRoughlyDistanceWeight);
  EXPECT_EQ(evaluate(BLACK, SQ_59, make_move(SQ_73, SQ_72, B_PAWN)),
            detail::kEvaluateRoughlyPromotionPenalty - detail::tl_pt_values[PAWN] +
                dist(SQ_59, SQ_72) * detail::kEvaluateRoughlyDistanceWeight);
  EXPECT_EQ(evaluate(WHITE, SQ_51, make_move(SQ_17, SQ_18, W_ROOK)),
            detail::kEvaluateRoughlyPromotionPenalty - detail::tl_pt_values[ROOK] +
                dist(SQ_51, SQ_18) * detail::kEvaluateRoughlyDistanceWeight);
  EXPECT_EQ(evaluate(BLACK, SQ_59, make_move_promote(SQ_73, SQ_72, B_PAWN)),
            -detail::tl_pt_values[PRO_PAWN] + dist(SQ_59, SQ_72) * detail::kEvaluateRoughlyDistanceWeight);
  EXPECT_EQ(evaluate(WHITE, SQ_51, make_move(SQ_17, SQ_18, W_DRAGON)),
            -detail::tl_pt_values[DRAGON] + dist(SQ_51, SQ_18) * detail::kEvaluateRoughlyDistanceWeight);
}

TEST_F(InitialEstimationTest, EvaluateRoughlyDistanceTermsMatchDist) {
  for (Square king_sq = SQ_ZERO; king_sq < SQ_NB_PLUS1; king_sq = static_cast<Square>(king_sq + 1)) {
    for (Square to = SQ_ZERO; to < SQ_NB; to = static_cast<Square>(to + 1)) {
      EXPECT_EQ(detail::kEvaluateRoughlyDistanceTerms[king_sq][to],
                dist(king_sq, to) * detail::kEvaluateRoughlyDistanceWeight);
    }
  }
}
}  // namespace komori::search
