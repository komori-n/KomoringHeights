#include <algorithm>
#include <sstream>
#include <string>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/search/pv/rule/validation.hpp"
#include "komori/shogi/move_picker.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
MovesFromRoot LongEffectMoves(Node& n, const std::string& text) {
  MovesFromRoot moves;
  std::istringstream input{text};
  std::string part;
  std::size_t applied = 0;
  const auto restore = Defer([&] {
    while (applied) {
      --applied;
      n.UndoMove();
    }
  });
  while (input >> part) {
    const auto move = USI::to_move(n.Pos(), part);
    if (!MoveList<LEGAL_ALL>{n.Pos()}.contains(move)) {
      return {};
    }
    moves.Push(move);
    n.DoMove(move);
    ++applied;
  }
  return moves;
}

// TT・無駄合除去を使わず、全王手・全合法応手を読む。未知や予算切れは成功にしない。
class LongEffectExactReader {
 public:
  int Shortest(Node& n) {
    for (int cap = 0; cap <= 18; ++cap) {
      if (Within(n, cap)) {
        return cap;
      }
      if (exhausted_) {
        return -1;
      }
    }
    return -1;
  }

  bool Exhausted() const { return exhausted_; }
  bool AtMost(Node& n, int cap) { return Within(n, cap); }

 private:
  bool Within(Node& n, int cap) {
    if (++reads_ > 5000000) {
      exhausted_ = true;
      return false;
    }
    if (n.RepetitionStart()) {
      return false;
    }
    const MovePicker moves{n};
    const bool attack = n.GetNodeType() == NodeType::kOrNode;
    if (moves.empty()) {
      return !attack && n.Pos().in_check();
    }
    if (!cap) {
      return false;
    }
    for (const auto& entry : moves) {
      const auto scope = n.DoMoveScoped(entry.move);
      const bool mate = Within(n, cap - 1);
      if (exhausted_) {
        return false;
      }
      if (mate == attack) {
        return attack;
      }
    }
    return !attack;
  }

  unsigned reads_{0};
  bool exhausted_{false};
};

TEST(LongEffectInterpositionTest, CertifiesRookDragonLanceBishopAndHorseWithoutChangingContext) {
  for (const auto& pair : {std::pair{"6p1k/6l2/8+P/9/9/9/9/9/2R6 b Pr2b4g4s4n3l15p 1", "P*1b 1a2a 7i2i"},
                           std::pair{"6p1k/6l2/8+P/9/9/9/9/9/2+R6 b Pr2b4g4s4n3l15p 1", "P*1b 1a2a 7i2i"},
                           std::pair{"6pk1/6l1P/8+P/9/9/9/9/9/7L1 w r2b4g4s4n3l15p 1", ""},
                           std::pair{"7b1/8k/7P1/7+P1/9/9/9/9/2B6 b P2r4g4s4n4l15p 1", "P*1c 1b1a 7i8h"},
                           std::pair{"7b1/8k/7P1/7+P1/9/9/9/9/2+B6 b P2r4g4s4n4l15p 1", "P*1c 1b1a 7i8h"}}) {
    SCOPED_TRACE(pair.first);
    TestNode n{pair.first, *pair.second ? NodeType::kOrNode : NodeType::kAndNode};
    const auto moves = LongEffectMoves(*n, pair.second);
    ASSERT_TRUE(!*pair.second || !moves.empty());
    ASSERT_TRUE(ValidatePvSuffix(*n, moves, nullptr));
    EXPECT_FALSE(IsStrictPvTerminal(*n, moves));
    const auto path = n->GetPathKey();
    const auto attack_hand = n->OrHand(), defense_hand = n->AndHand();
    const auto* state = n.Pos().state();
    PvCaptureTerminalStatus status;
    ASSERT_TRUE(HasCertifiedCaptureMateTerminal(*n, moves, kAlwaysTrue, &status));
    EXPECT_EQ(status.kind, PvCaptureTerminalKind::kDescendingLongEffect);
    EXPECT_GE(status.states, 2U);
    EXPECT_LE(status.states, 16U);
    EXPECT_GT(status.evasions, 0U);
    EXPECT_LE(status.evasions, 392U);
    EXPECT_EQ(n.Pos().sfen(), pair.first);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_EQ(n->OrHand(), attack_hand);
    EXPECT_EQ(n->AndHand(), defense_hand);
    EXPECT_EQ(n.Pos().state(), state);
    EXPECT_TRUE(n->MovesFromStart().empty());
  }
}

TEST(LongEffectInterpositionTest, KeepsLegalMidCapturePromotionAsSeparateCertifiedState) {
  for (const auto& pair : {std::pair{"6p1k/6l2/8+P/9/9/9/9/9/2R6 b Pr2b4g4s4n3l15p 1", "P*1b 1a2a 7i2i G*2c 2i2c+"},
                           std::pair{"7b1/8k/7P1/7+P1/9/9/9/9/2B6 b P2r4g4s4n4l15p 1", "P*1c 1b1a 7i8h G*3c 8h3c+"}}) {
    TestNode n{pair.first, NodeType::kOrNode};
    const auto moves = LongEffectMoves(*n, pair.second);
    ASSERT_EQ(moves.size(), 5U);
    ASSERT_TRUE(is_promote(moves.back()));
    EXPECT_TRUE(HasCertifiedCaptureMateTerminal(*n, moves, kAlwaysTrue));
    EXPECT_EQ(n.Pos().sfen(), pair.first);
  }
}

TEST(LongEffectInterpositionTest, LancePromotionCannotCarryItsLongEffectOrRemoveDistanceTwoByGeometry) {
  TestNode n{"6pk1/9/6G2/9/7L1/9/9/9/9 w 4P2r2b3g4s4n3l13p 2", NodeType::kAndNode};
  const auto block = USI::to_move(n.Pos(), "G*2c");
  ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(block));
  EXPECT_EQ(detail::InterpositionDistanceFromKing(*n, block), 2);
  EXPECT_FALSE(detail::HasUnpinnedDefenderEffectTo(*n, to_sq(block)));
  EXPECT_TRUE(detail::MayNeedCrossPointCheck(*n, to_sq(block)));
  // 玉の逃げと有効合を残す局面全体を、終端の再合駒証明で省略しない。
  EXPECT_FALSE(HasCertifiedCaptureMateTerminal(*n, {}, kAlwaysTrue));
  const auto drop = n->DoMoveScoped(block);
  EXPECT_TRUE(detail::IsLegalVirtualCheckerVariant(n.Pos(), SQ_25, SQ_23, false));
  EXPECT_FALSE(detail::IsLegalVirtualCheckerVariant(n.Pos(), SQ_25, SQ_23, true));
  const auto nonpromoted = n->DoMoveScoped(n.Pos().to_move(make_move16(SQ_25, SQ_23)));
  EXPECT_FALSE(HasCertifiedCaptureMateTerminal(*n, {}, kAlwaysTrue));
}

TEST(LongEffectInterpositionTest, LanceDistanceTwoBoundaryIsIndependentOfDropRank) {
  const char* sfen = "6pk1/9/6G2/9/9/9/9/9/9 b L4P2r2b3g4s4n3l13p 1";
  TestNode n{sfen, NodeType::kOrNode};
  for (const char rank : {'d', 'e', 'f', 'g', 'h', 'i'}) {
    const auto text = std::string{"L*2"} + rank;
    SCOPED_TRACE(text);
    const auto lance = USI::to_move(n.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(lance));
    const auto attack = n->DoMoveScoped(lance);
    for (const auto* block_text : {"G*2c", "G*2b"}) {
      const auto block = USI::to_move(n.Pos(), block_text);
      ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(block));
      EXPECT_TRUE(detail::MayNeedCrossPointCheck(*n, to_sq(block)));
      const auto drop = n->DoMoveScoped(block);
      EXPECT_TRUE(detail::IsLegalVirtualCheckerVariant(n.Pos(), to_sq(lance), to_sq(block), false));
      const bool adjacent = to_sq(block) == SQ_22;
      EXPECT_EQ(detail::IsLegalVirtualCheckerVariant(n.Pos(), to_sq(lance), to_sq(block), true), adjacent);
      if (adjacent) {
        const auto promote = detail::MakeVirtualCheckerMove(n.Pos(), to_sq(lance), to_sq(block), true);
        const auto take = n->DoMoveScoped(promote);
        EXPECT_EQ(type_of(n.Pos().piece_on(SQ_22)), PRO_LANCE);
        EXPECT_TRUE(n.Pos().is_mated());
      }
    }
  }
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_TRUE(n->MovesFromStart().empty());
}

TEST(LongEffectInterpositionTest, ArtificialRookHasEffectiveKingEscapeAfterActualThirdPly) {
  const char* sfen = "3+p+p+p+p+p+p/3l4k/3p5/5+Pp1+P/9/9/9/8p/8R b 3Pr2b4g4s4n3l4p 1";
  TestNode n{sfen, NodeType::kOrNode};
  const auto prefix = LongEffectMoves(*n, "P*1c 1b2b 1i2i");
  ASSERT_EQ(prefix.size(), 3U);
  EXPECT_FALSE(HasCertifiedCaptureMateTerminal(*n, prefix, kAlwaysTrue));
  {
    const auto rolled = RollForwardScoped(*n, Span<const Move>{&prefix[0], prefix.size()});
    EXPECT_TRUE(n.Pos().in_check());
    const auto escape = USI::to_move(n.Pos(), "2b3b");
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(escape));
    EXPECT_FALSE(IsInterposition(*n, escape));
  }
  EXPECT_EQ(n.Pos().sfen(), sfen);
}

TEST(LongEffectInterpositionTest, RawReturnedHandMateDoesNotImplyEqualShortestLength) {
  const char* sfen = "6pk1/9/6G2/9/9/9/9/9/9 b L4P2r2b3g4s4n3l13p 1";
  TestNode n{sfen, NodeType::kOrNode};
  for (const auto* text : {"G*2d", "P*2d"}) {
    const auto lance = n->DoMoveScoped(USI::to_move(n.Pos(), "L*2e"));
    const auto block = USI::to_move(n.Pos(), text);
    const auto drop = n->DoMoveScoped(block);
    const auto capture = n.Pos().to_move(make_move16(SQ_25, SQ_24));
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(capture));
    const auto take = n->DoMoveScoped(capture);
    LongEffectExactReader native;
    const int actual = native.Shortest(*n);
    const auto attack_hand = n->OrHand(), defense_hand = n->AndHand();
    const auto piece = move_dropped_piece(block);
    n.Pos().steal_hand(piece);
    const auto restore = Defer([&] { n.Pos().give_hand(piece); });
    EXPECT_EQ(hand_count(n->OrHand(), piece), hand_count(attack_hand, piece) - 1);
    EXPECT_EQ(hand_count(n->AndHand(), piece), hand_count(defense_hand, piece) + 1);
    LongEffectExactReader returned;
    const int virtual_length = returned.Shortest(*n);
    ASSERT_FALSE(native.Exhausted());
    ASSERT_FALSE(returned.Exhausted());
    ASSERT_GE(actual, 0);
    ASSERT_EQ(virtual_length, 14);
    EXPECT_EQ(actual, piece == GOLD ? 4 : 14);
    EXPECT_EQ(actual == virtual_length, piece == PAWN);
  }
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_TRUE(n->MovesFromStart().empty());
}

TEST(LongEffectInterpositionTest, ArtificialGoldBlockHasARealCapturedHandLengthAdvantage) {
  const char* sfen = "3+p+p+p+p+p+p/3l4k/3p5/5+Pp1+P/9/9/9/8p/8R b 3Pr2b4g4s4n3l4p 1";
  TestNode n{sfen, NodeType::kOrNode};
  const auto prefix = LongEffectMoves(*n, "P*1c 1b2b 1i2i G*2h 2i2h");
  ASSERT_EQ(prefix.size(), 5U);
  {
    const auto rolled = RollForwardScoped(*n, Span<const Move>{&prefix[0], prefix.size()});
    LongEffectExactReader native;
    ASSERT_EQ(native.Shortest(*n), 2);
    ASSERT_FALSE(native.Exhausted());
    const auto hand = n->OrHand();
    n.Pos().steal_hand(GOLD);
    const auto restore = Defer([&] { n.Pos().give_hand(GOLD); });
    ASSERT_EQ(hand_count(n->OrHand(), GOLD), hand_count(hand, GOLD) - 1);
    LongEffectExactReader returned;
    EXPECT_FALSE(returned.AtMost(*n, 2));
    ASSERT_FALSE(returned.Exhausted());
    // 返却側の正確な長さは主張しない。2手以下でないだけで最短2手との不等値は確定する。
  }
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_TRUE(n->MovesFromStart().empty());
}
}  // namespace
}  // namespace komori::search
