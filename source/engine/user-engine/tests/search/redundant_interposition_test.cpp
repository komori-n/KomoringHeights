#include "komori/search/pv/rule/redundant_interposition.hpp"

#include <atomic>
#include <cstdint>
#include <optional>
#include <vector>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/common/defer.hpp"
#include "komori/search/pv/rule/validation.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

Move ToMove(const Position& pos, const std::string& move) {
  const Move parsed = USI::to_move(pos, move);
  EXPECT_NE(parsed, MOVE_NONE) << move;
  return parsed;
}

bool IsLegalVirtualCheckerVariantByMoveGeneration(const Position& pos,
                                                  const MoveList<LEGAL_ALL>& legal_moves,
                                                  Square checker,
                                                  Square dest,
                                                  bool promote) {
  const Piece checker_piece = pos.piece_on(checker);
  if (checker_piece == NO_PIECE || color_of(checker_piece) != pos.side_to_move()) {
    return false;
  }

  const Move move = detail::MakeVirtualCheckerMove(pos, checker, dest, promote);
  return pos.pseudo_legal_s<true>(move) && pos.legal(move) && pos.gives_check(move) && legal_moves.contains(move);
}

TEST(RedundantInterpositionTest, FixedCaptureLengthDoesNotUseTheShortNonCaptureAttack) {
  TestNode n{"9/9/6l+pl/6p1k/6l2/l1n4PR/gnng2+P1P/bsss3N1/rbgg5 w S13p 1", NodeType::kAndNode};
  std::atomic_uint64_t nodes{0};
  n.Pos().set_nodes(&nodes);
  const auto sfen = n.Pos().sfen();
  const auto path = n->GetPathKey();
  const auto pawns_before = hand_count(n->OrHand(), PAWN);
  const auto defense = ToMove(n.Pos(), "P*1e");
  Move capture{MOVE_NONE};
  {
    const auto response = n->DoMoveScoped(defense);
    capture = ToMove(n.Pos(), "1f1e");
    const auto short_attack = ToMove(n.Pos(), "S*2e");
    ASSERT_TRUE(n.Pos().legal(short_attack));
    const auto check = n->DoMoveScoped(short_attack);
    ASSERT_EQ(MoveList<LEGAL_ALL>{n.Pos()}.size(), 0U);
  }
  unsigned reads = 0;
  const auto bound = ReadReturnedMate<ReturnedMateRead::kFixedCapture>(
      *n, defense, capture,
      [&](Node& current) -> std::optional<MateLen> {
        ++reads;
        EXPECT_EQ(current.MovesFromStart().back(), capture);
        EXPECT_EQ(hand_count(current.OrHand(), PAWN), pawns_before + 1);
        // 参照例Eの捕獲後４手上界。その合法な一線も実盤面で確認する。
        unsigned advanced = 0;
        for (const auto* text : {"1d1e", "1g1f", "1e1d", "S*2e"}) {
          const auto move = ToMove(current.Pos(), text);
          EXPECT_TRUE(current.Pos().legal(move));
          current.DoMove(move);
          ++advanced;
        }
        EXPECT_EQ(MoveList<LEGAL_ALL>{current.Pos()}.size(), 0U);
        while (advanced > 0) {
          current.UndoMove();
          --advanced;
        }
        return MateLen{4};
      },
      kAlwaysTrue);
  ASSERT_TRUE(bound);
  EXPECT_EQ(reads, 1U);
  EXPECT_EQ(bound->capture, capture);
  EXPECT_EQ(bound->branch_upper, MateLen{6});
  EXPECT_GT(bound->branch_upper, MateLen{2} + 3);  // 非捕獲の２手を使えば誤って除去する。
  EXPECT_LE(bound->branch_upper, MateLen{4} + 3);  // 同じ捕獲が比較上限内なら除去可能である。
  EXPECT_EQ(n.Pos().sfen(), sfen);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_TRUE(n->MovesFromStart().empty());
}

TEST(RedundantInterpositionTest, UnknownOrCancelledFixedCaptureKeepsTheDefenseAndRestoresHistory) {
  TestNode n{"9/9/6l+pl/6p1k/6l2/l1n4PR/gnng2+P1P/bsss3N1/rbgg5 w S13p 1", NodeType::kAndNode};
  std::atomic_uint64_t nodes{0};
  n.Pos().set_nodes(&nodes);
  const auto sfen = n.Pos().sfen();
  const auto path = n->GetPathKey();
  const auto defense = ToMove(n.Pos(), "P*1e");
  for (const auto limit : {0U, 1U, 2U, 100U}) {
    unsigned calls = 0;
    const auto bound = ReadReturnedMate<ReturnedMateRead::kFixedCapture>(
        *n, defense, std::nullopt,
        [&](Node&) -> std::optional<MateLen> { return limit == 100 ? std::nullopt : std::optional{MateLen{4}}; },
        [&] { return calls++ < limit; });
    EXPECT_FALSE(bound);
    EXPECT_EQ(n.Pos().sfen(), sfen);
    EXPECT_EQ(n->GetPathKey(), path);
    EXPECT_TRUE(n->MovesFromStart().empty());
  }
}

TEST(RedundantInterpositionTest, CertifiedTerminalForExactFixedCaptureUsesRealHistory) {
  TestNode n{"6p1k/6l2/8+P/9/9/9/9/9/2R6 b Pr2b4g4s4n3l15p 1", NodeType::kOrNode};
  std::atomic_uint64_t nodes{0};
  n.Pos().set_nodes(&nodes);
  for (const auto* text : {"P*1b", "1a2a", "7i2i"}) {
    const auto move = ToMove(n.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(move));
    ASSERT_FALSE(n->RepetitionStartOrInferiorAfter(move));
    n->DoMove(move);
  }
  const auto defense = ToMove(n.Pos(), "P*2h");
  const auto wrong_capture = make_move(SQ_29, SQ_27, B_ROOK);
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  const auto history = n->MovesFromStart().size();
  unsigned checks = 0;
  const auto read = [&](Node& current) -> std::optional<MateLen> {
    EXPECT_EQ(current.MovesFromStart().size(), history + 2);
    EXPECT_EQ(USI::move(current.MovesFromStart().back()), "2i2h");
    ++checks;
    return HasCertifiedCaptureMateTerminal(current, {}, kAlwaysTrue) ? std::optional{MateLen::Zero()} : std::nullopt;
  };
  const auto bound = ReadReturnedMate<ReturnedMateRead::kFixedCapture>(*n, defense, std::nullopt, read, kAlwaysTrue);
  ASSERT_TRUE(bound);
  EXPECT_EQ(USI::move(bound->capture), "2i2h");
  EXPECT_EQ(bound->branch_upper, MateLen{2});
  EXPECT_EQ(checks, 1U);
  EXPECT_FALSE(ReadReturnedMate<ReturnedMateRead::kFixedCapture>(*n, defense, wrong_capture, read, kAlwaysTrue));
  EXPECT_FALSE(ReadReturnedMate<ReturnedMateRead::kFixedCapture>(*n, defense, std::nullopt, read, kAlwaysFalse));
  EXPECT_EQ(checks, 1U);
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(n->MovesFromStart().size(), history);
  unsigned compared = 0;
  for (const Move drop : MoveList<LEGAL_ALL>{n.Pos()}) {
    ASSERT_TRUE(is_drop(drop));
    const auto certified = ReadReturnedMate<ReturnedMateRead::kFixedCapture>(
        *n, drop, std::nullopt,
        [](Node& current) -> std::optional<MateLen> {
          return HasCertifiedCaptureMateTerminal(current, {}, kAlwaysTrue) ? std::optional{MateLen::Zero()}
                                                                           : std::nullopt;
        },
        kAlwaysTrue);
    ASSERT_TRUE(certified) << USI::move(drop);
    EXPECT_EQ(to_sq(certified->capture), to_sq(drop));
    EXPECT_EQ(certified->branch_upper, MateLen{2});
    ++compared;
  }
  EXPECT_EQ(compared, 48U);
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(n->MovesFromStart().size(), history);
}

TEST(RedundantInterpositionTest, FixedCaptureLimitTracksCurrentTotalBudget) {
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 7499, 10000, 2000));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 7500, 10000, 2000));
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 7500, 10000, 1023));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 7500, 10000, 1024));
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(false, 7500, 10000, 2000));
  // 一時的な上限変更と復元のたび、その時点の上限で判定する。
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 7500, 12000, 2000));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 7500, 10000, 2000));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 7500, 8000, 2000));
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 7499, 10000, 2000));
  // 端数は予約分を切り捨て、残りを制限前の枠にする。
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 0, 0, 1023));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 0, 0, 1024));
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 0, 1, 1024));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 1, 1, 1024));
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 1, 2, 1024));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 2, 2, 1024));
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 2, 3, 1024));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 3, 3, 1024));
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 2, 4, 1024));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 3, 4, 1024));
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 3, 5, 1024));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 4, 5, 1024));
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 5, 7, 1024));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 6, 7, 1024));
  EXPECT_FALSE(detail::FixedCaptureReadLimitHit(true, 13835058055282163711ULL, 18446744073709551615ULL, 1024));
  EXPECT_TRUE(detail::FixedCaptureReadLimitHit(true, 13835058055282163712ULL, 18446744073709551615ULL, 1024));
}

TEST(RedundantInterpositionTest, FixedCaptureMeterChargesTheSharedBudgetPerReadNotPerEntry) {
  std::uint64_t shared_reads = 0;
  std::uint64_t shared_limit = 10;
  const bool limit_local = false;
  detail::FixedCaptureReadMeter meter{limit_local, shared_reads, shared_limit};

  // 局面内のTT entry走査は、共有枠を消費せず局所カウンタだけを進める。
  for (int i = 0; i < 100; ++i) {
    ASSERT_TRUE(meter.ConsumeEntry(false));
  }
  EXPECT_EQ(shared_reads, 0U);
  EXPECT_EQ(meter.LocalReads(), 100U);

  // 防御・捕獲・局面の読取は共有枠を1つずつ消費し、枠に達したら止まる。
  for (std::uint64_t i = 0; i < shared_limit; ++i) {
    ASSERT_TRUE(meter.ConsumeRead(false));
  }
  EXPECT_EQ(shared_reads, shared_limit);
  EXPECT_FALSE(meter.ConsumeRead(false));
  EXPECT_FALSE(meter.ConsumeEntry(false));
  EXPECT_EQ(shared_reads, shared_limit);

  // 枠を広げれば再開でき、停止要求は枠に余裕があっても読取を止める。
  shared_limit = 20;
  EXPECT_TRUE(meter.ConsumeEntry(false));
  EXPECT_FALSE(meter.ConsumeEntry(true));
  EXPECT_FALSE(meter.ConsumeRead(true));
}

TEST(RedundantInterpositionTest, FixedCaptureMeterLocalLimitCountsEntriesAfterThreeQuartersOfTheSharedBudget) {
  std::uint64_t shared_reads = 7500;
  std::uint64_t shared_limit = 10000;
  const bool limit_local = true;
  detail::FixedCaptureReadMeter meter{limit_local, shared_reads, shared_limit};
  for (int i = 0; i < 1024; ++i) {
    ASSERT_TRUE(meter.ConsumeEntry(false)) << i;
  }
  EXPECT_EQ(shared_reads, 7500U);
  EXPECT_FALSE(meter.ConsumeEntry(false));
  EXPECT_FALSE(meter.ConsumeRead(false));
}

TEST(RedundantInterpositionTest, SharedFixedCaptureBudgetKeepsLaterDefenseWhenReadIsIncomplete) {
  TestNode n{"6p1k/6l2/8+P/9/9/9/9/9/2R6 b Pr2b4g4s4n3l15p 1", NodeType::kOrNode};
  std::atomic_uint64_t nodes{0};
  n.Pos().set_nodes(&nodes);
  for (const auto* text : {"P*1b", "1a2a", "7i2i"}) {
    const Move move = ToMove(n.Pos(), text);
    ASSERT_TRUE(MoveList<LEGAL_ALL>{n.Pos()}.contains(move));
    n->DoMove(move);
  }
  std::vector<Move> defenses;
  for (const Move move : MoveList<LEGAL_ALL>{n.Pos()}) {
    if (is_drop(move) && to_sq(move) == SQ_28) {
      defenses.push_back(move);
    }
  }
  ASSERT_GE(defenses.size(), 2U);
  const auto before = n.Pos().sfen();
  const auto path = n->GetPathKey();
  const auto history = n->MovesFromStart().size();
  const auto fixed_capture = make_move(SQ_29, SQ_28, B_ROOK);
  std::uint64_t reads = 1020;
  std::uint64_t total_reads = 7500;
  const auto consume = [&] {
    if (detail::FixedCaptureReadLimitHit(true, total_reads, 10000, reads)) {
      return false;
    }
    ++reads;
    ++total_reads;
    return true;
  };
  const auto read = [](Node& current) -> std::optional<MateLen> {
    return HasCertifiedCaptureMateTerminal(current, {}, kAlwaysTrue) ? std::optional{MateLen::Zero()} : std::nullopt;
  };
  const auto first = ReadReturnedMate<ReturnedMateRead::kFixedCapture>(*n, defenses[0], fixed_capture, read, consume);
  ASSERT_TRUE(first);
  EXPECT_EQ(reads, 1023U);
  const auto second = ReadReturnedMate<ReturnedMateRead::kFixedCapture>(*n, defenses[1], fixed_capture, read, consume);
  EXPECT_FALSE(second);
  EXPECT_EQ(reads, 1024U);
  EXPECT_EQ(n.Pos().sfen(), before);
  EXPECT_EQ(n->GetPathKey(), path);
  EXPECT_EQ(n->MovesFromStart().size(), history);
}

TEST(RedundantInterpositionTest, ComputesInterpositionDistanceFromKing) {
  TestNode n{"4k4/9/9/9/9/9/9/4R4/4K4 w g 1", NodeType::kAndNode};

  const Move adjacent_drop = ToMove(n.Pos(), "G*5b");
  const Move far_drop = ToMove(n.Pos(), "G*5d");

  EXPECT_TRUE(IsInterposition(*n, adjacent_drop));
  EXPECT_TRUE(IsInterposition(*n, far_drop));
  EXPECT_EQ(detail::InterpositionDistanceFromKing(*n, adjacent_drop), 1);
  EXPECT_EQ(detail::InterpositionDistanceFromKing(*n, far_drop), 3);
}

TEST(RedundantInterpositionTest, RequiresVirtualComparisonForLanceAndCrossPointRook) {
  TestNode cross_point{"4k4/9/9/4LB3/9/9/9/9/4K4 w g 1", NodeType::kAndNode};
  const Move cross_point_drop = ToMove(cross_point.Pos(), "G*5c");

  EXPECT_TRUE(IsInterposition(*cross_point, cross_point_drop));
  EXPECT_TRUE(detail::MayNeedCrossPointCheck(*cross_point, to_sq(cross_point_drop)));

  TestNode no_bishop_effect{"4k4/9/9/4L4/9/9/9/9/4K4 w g 1", NodeType::kAndNode};
  const Move plain_drop = ToMove(no_bishop_effect.Pos(), "G*5c");

  EXPECT_TRUE(IsInterposition(*no_bishop_effect, plain_drop));
  EXPECT_TRUE(detail::MayNeedCrossPointCheck(*no_bishop_effect, to_sq(plain_drop)));
}

TEST(RedundantInterpositionTest, ConstructsVirtualCaptureWithTwoMovesAndRestoresNode) {
  TestNode n{"4k4/9/9/9/9/9/9/4+R4/4K4 w gs 1", NodeType::kAndNode};
  std::atomic_uint64_t nodes{0};
  n.Pos().set_nodes(&nodes);

  const std::string original_sfen = n.Pos().sfen();
  const Key original_key = n->GetKey();
  const Key original_path_key = n->GetPathKey();
  const Depth original_depth = n->GetDepth();
  const std::size_t original_move_count = n->MovesFromStart().size();

  {
    const auto drop_scope = n->DoMoveScoped<kSkipRepetitionJudge>(ToMove(n.Pos(), "G*5b"));
    const auto capture_scope = n->DoMoveScoped<kSkipRepetitionJudge>(ToMove(n.Pos(), "5h5b"));
    n.Pos().steal_hand(GOLD);
    const auto hand_scope = Defer([&n] { n.Pos().give_hand(GOLD); });

    EXPECT_EQ(n.Pos().sfen(), "4k4/4+R4/9/9/9/9/9/9/4K4 w gs 3");
    EXPECT_EQ(n->GetNodeType(), NodeType::kAndNode);
  }

  EXPECT_EQ(nodes, 2U);
  EXPECT_EQ(n.Pos().sfen(), original_sfen);
  EXPECT_EQ(n->GetKey(), original_key);
  EXPECT_EQ(n->GetPathKey(), original_path_key);
  EXPECT_EQ(n->GetDepth(), original_depth);
  EXPECT_EQ(n->MovesFromStart().size(), original_move_count);
}

TEST(RedundantInterpositionTest, ChecksLegalVirtualCheckerPromotionVariants) {
  TestNode optional_promotion{"8k/6+P2/6B2/9/9/9/9/9/4K4 b 2rb4g4s4n4l17p 2", NodeType::kOrNode};
  EXPECT_TRUE(detail::IsLegalVirtualCheckerVariant(optional_promotion.Pos(), SQ_33, SQ_22, false));
  EXPECT_TRUE(detail::IsLegalVirtualCheckerVariant(optional_promotion.Pos(), SQ_33, SQ_22, true));

  TestNode mandatory_promotion{"8k/7P1/9/9/9/9/9/9/4K4 b - 1", NodeType::kOrNode};
  EXPECT_FALSE(detail::IsLegalVirtualCheckerVariant(mandatory_promotion.Pos(), SQ_22, SQ_21, false));
  EXPECT_TRUE(detail::IsLegalVirtualCheckerVariant(mandatory_promotion.Pos(), SQ_22, SQ_21, true));

  TestNode no_promotion{"8k/9/9/9/4B4/9/9/9/4K4 b - 1", NodeType::kOrNode};
  EXPECT_TRUE(detail::IsLegalVirtualCheckerVariant(no_promotion.Pos(), SQ_55, SQ_44, false));
  EXPECT_FALSE(detail::IsLegalVirtualCheckerVariant(no_promotion.Pos(), SQ_55, SQ_44, true));

  TestNode mandatory_knight_promotion{"8k/9/9/6N2/9/9/9/9/4K4 b - 1", NodeType::kOrNode};
  EXPECT_FALSE(detail::IsLegalVirtualCheckerVariant(mandatory_knight_promotion.Pos(), SQ_34, SQ_22, false));
  EXPECT_TRUE(detail::IsLegalVirtualCheckerVariant(mandatory_knight_promotion.Pos(), SQ_34, SQ_22, true));
}

TEST(RedundantInterpositionTest, RejectsPinnedVirtualCheckerMove) {
  TestNode pinned_checker{"4r3k/9/9/9/4B4/9/9/9/4K4 b - 1", NodeType::kOrNode};

  EXPECT_FALSE(detail::IsLegalVirtualCheckerVariant(pinned_checker.Pos(), SQ_55, SQ_44, false));
  EXPECT_FALSE(detail::IsLegalVirtualCheckerVariant(pinned_checker.Pos(), SQ_55, SQ_44, true));
}

TEST(RedundantInterpositionTest, RejectsNonCheckAndNonEvasionMoves) {
  TestNode non_check{"8k/9/9/9/4B4/9/9/9/4K4 b - 1", NodeType::kOrNode};
  EXPECT_FALSE(detail::IsLegalVirtualCheckerVariant(non_check.Pos(), SQ_55, SQ_46, false));

  TestNode non_evasion{"R7k/9/9/9/4r4/9/9/9/4K4 b - 1", NodeType::kOrNode};
  ASSERT_TRUE(non_evasion.Pos().in_check());
  EXPECT_FALSE(detail::IsLegalVirtualCheckerVariant(non_evasion.Pos(), SQ_91, SQ_21, false));
}

TEST(RedundantInterpositionTest, MatchesLegalMoveGenerationAcrossRepresentativePositions) {
  const char* sfens[] = {
      "8k/6+P2/6B2/9/9/9/9/9/4K4 b 2rb4g4s4n4l17p 2",
      "4r3k/9/9/9/4B4/9/9/9/4K4 b - 1",
      "R7k/9/9/9/4r4/9/9/9/4K4 b - 1",
      "8k/9/9/6N2/9/9/9/9/4K4 b - 1",
      "8k/9/9/9/9/2n6/9/9/K8 w - 1",
      "ln1gkg1nl/6+P2/2sppps1p/2p3p2/p8/P1P1P3P/2NP1PP2/3s1KSR1/L1+b2G1NL w R2Pbgp 1",
      "+B7+B/7R1/2R6/9/3Sk1G2/6G2/3+PS1+P2/9/4L1N1K b GSNLPgs2n2l15p 1",
  };

  for (const char* sfen : sfens) {
    Position pos;
    StateInfo state;
    pos.set(sfen, &state, Threads[0]);
    const MoveList<LEGAL_ALL> legal_moves{pos};
    SCOPED_TRACE(sfen);

    for (int checker = SQ_ZERO; checker < SQ_NB; ++checker) {
      for (int dest = SQ_ZERO; dest < SQ_NB; ++dest) {
        for (const bool promote : {false, true}) {
          const auto checker_sq = static_cast<Square>(checker);
          const auto dest_sq = static_cast<Square>(dest);
          const bool expected =
              IsLegalVirtualCheckerVariantByMoveGeneration(pos, legal_moves, checker_sq, dest_sq, promote);
          EXPECT_EQ(detail::IsLegalVirtualCheckerVariant(pos, checker_sq, dest_sq, promote), expected)
              << "checker=" << checker << " dest=" << dest << " promote=" << promote;
        }
      }
    }
  }
}

TEST(RedundantInterpositionTest, VirtualKingEscapeKeepsLongMoveInterposition) {
  TestNode n{"4k4/9/5g3/4R4/9/9/9/9/4K4 w - 1", NodeType::kAndNode};
  const Move move_block = ToMove(n.Pos(), "4c5c");

  EXPECT_TRUE(IsInterposition(*n, move_block));
  EXPECT_TRUE(detail::HasVirtualKingEscape(*n, from_sq(move_block)));
  EXPECT_TRUE(detail::IsValidMoveInterposition(*n, move_block));
}

TEST(RedundantInterpositionTest, VacatedKingSquareDoesNotHideCheckerEffect) {
  TestNode n{"7l1/7lk/7l1/7r1/nn5N1/sss5R/nlg6/bgg5p/bgs6 w 17p 2", NodeType::kAndNode};
  const Move move_block = ToMove(n.Pos(), "2d1d");

  EXPECT_TRUE(MoveList<LEGAL_ALL>(n.Pos()).contains(move_block));
  EXPECT_TRUE(IsInterposition(*n, move_block));
  EXPECT_FALSE(detail::HasVirtualKingEscape(*n, from_sq(move_block)));
  EXPECT_FALSE(detail::IsValidMoveInterposition(*n, move_block));
}

TEST(RedundantInterpositionTest, VacatedMoveOriginOpensDefenderEffect) {
  TestNode n{"7gl/7sk/7n1/5r1g1/9/8R/9/9/K8 w 2B2G3S3N3L18P 1", NodeType::kAndNode};
  const Move move_block = ToMove(n.Pos(), "2d1d");

  EXPECT_TRUE(MoveList<LEGAL_ALL>(n.Pos()).contains(move_block));
  EXPECT_TRUE(IsInterposition(*n, move_block));
  EXPECT_TRUE(detail::HasUnpinnedDefenderEffectTo(*n, to_sq(move_block), from_sq(move_block)));
  EXPECT_TRUE(detail::IsValidMoveInterposition(*n, move_block));
}

TEST(RedundantInterpositionTest, VirtualMoveRecomputesPinnedDefenders) {
  TestNode n{"9/8k/7s1/6r2/5B3/8R/9/9/K8 w B4G3S4N4L18P 1", NodeType::kAndNode};
  const Move move_block = ToMove(n.Pos(), "2c1d");

  EXPECT_TRUE(MoveList<LEGAL_ALL>(n.Pos()).contains(move_block));
  EXPECT_FALSE(n.Pos().pinned_pieces(n->Us()) & Bitboard(SQ_34));
  EXPECT_TRUE(n.Pos().pinned_pieces(n->Us(), from_sq(move_block), to_sq(move_block)) & Bitboard(SQ_34));
  EXPECT_FALSE(detail::HasUnpinnedDefenderEffectTo(*n, to_sq(move_block), from_sq(move_block)));
}

TEST(RedundantInterpositionTest, CrossPointCheckAppliesToRookAndLanceButNotBishop) {
  TestNode rook{"9/9/9/9/2B1k4/9/9/9/4R3K w g 1", NodeType::kAndNode};
  const Move rook_drop = ToMove(rook.Pos(), "G*5g");
  EXPECT_TRUE(IsInterposition(*rook, rook_drop));
  EXPECT_TRUE(detail::MayNeedCrossPointCheck(*rook, to_sq(rook_drop)));

  TestNode rook_without_bishop{"9/9/9/9/4k4/9/9/9/4R3K w g 1", NodeType::kAndNode};
  const Move plain_drop = ToMove(rook_without_bishop.Pos(), "G*5g");
  EXPECT_FALSE(detail::MayNeedCrossPointCheck(*rook_without_bishop, to_sq(plain_drop)));

  TestNode bishop{"9/9/9/9/2B1k4/9/9/9/8B w g 1", NodeType::kAndNode};
  const Move bishop_drop = ToMove(bishop.Pos(), "G*3g");
  EXPECT_TRUE(IsInterposition(*bishop, bishop_drop));
  EXPECT_FALSE(detail::MayNeedCrossPointCheck(*bishop, to_sq(bishop_drop)));
}

TEST(RedundantInterpositionTest, HasMateWithinSkipBlocksOmitsEveryInterposition) {
  TestNode and_node{"9/9/3B5/9/9/9/4+R2S1/7+B1/8k w R2S4gs4n4l18p 1", NodeType::kAndNode};
  std::uint64_t budget = 1000000;
  EXPECT_EQ(ReadReturnedMate<ReturnedMateRead::kWithin>(*and_node, 4, budget, /*skip_blocks=*/true),
            std::optional{true});
  budget = 1000000;
  EXPECT_EQ(ReadReturnedMate<ReturnedMateRead::kWithin>(*and_node, 2, budget, /*skip_blocks=*/true),
            std::optional{false});
}

TEST(RedundantInterpositionTest, HasMateWithinCountsEveryDefenseWithoutTt) {
  TestNode or_node{"8k/9/8P/9/9/9/9/9/9 b G2r2b3g4s4n4l17p 1", NodeType::kOrNode};
  std::uint64_t budget = 1000;
  EXPECT_EQ(ReadReturnedMate<ReturnedMateRead::kWithin>(*or_node, 0, budget), std::optional{false});
  EXPECT_EQ(ReadReturnedMate<ReturnedMateRead::kWithin>(*or_node, 1, budget), std::optional{true});

  // 合駒を省けば4手で詰むが、合駒を含む全応手では6手かかる。
  TestNode and_node{"9/9/3B5/9/9/9/4+R2S1/7+B1/8k w R2S4gs4n4l18p 1", NodeType::kAndNode};
  budget = 1000000;
  EXPECT_EQ(ReadReturnedMate<ReturnedMateRead::kWithin>(*and_node, 4, budget), std::optional{false});
  budget = 1000000;
  EXPECT_EQ(ReadReturnedMate<ReturnedMateRead::kWithin>(*and_node, 6, budget), std::optional{true});
  budget = 1;
  EXPECT_EQ(ReadReturnedMate<ReturnedMateRead::kWithin>(*and_node, 6, budget), std::nullopt);
}

}  // namespace
}  // namespace komori::search
