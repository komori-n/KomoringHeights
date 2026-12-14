#include <algorithm>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>
#include <usi.h>

#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
// TT や局面を使わず、比較関数の優先順位だけを固定する。candidate.move は識別用の番号である。
ResolveCandidate MakeCandidate(int id, PnDn pn, PnDn dn, std::uint32_t len = 0) {
  ResolveCandidate candidate{};
  candidate.move = static_cast<Move>(id);
  candidate.lookup.pn = pn;
  candidate.lookup.dn = dn;
  candidate.lookup.len = MateLen{len};
  return candidate;
}

// `better` が `worse` より前に並び、逆順は成立しない（狭義弱順序の非対称性）。
void ExpectOrder(bool (*prefer)(const ResolveCandidate&, const ResolveCandidate&),
                 const ResolveCandidate& better,
                 const ResolveCandidate& worse) {
  EXPECT_TRUE(prefer(better, worse));
  EXPECT_FALSE(prefer(worse, better));
}

// 前の項目が同じときだけ次の項目が効くことを見るため、残りの項目を同値にした OR 側の基準候補を作る。
ResolveCandidate OrBase(int id) {
  return MakeCandidate(id, 1, 1, 5);
}
}  // namespace

TEST(PreferResolveMateOrCandidateTest, SmallerPnThenSmallerDnWins) {
  ExpectOrder(PreferResolveMateOrCandidate, MakeCandidate(2, 1, 9, 9), MakeCandidate(1, 2, 1, 1));
  ExpectOrder(PreferResolveMateOrCandidate, MakeCandidate(2, 3, 1, 9), MakeCandidate(1, 3, 2, 1));
}

TEST(PreferResolveMateOrCandidateTest, TerminalProvenBeatsLongerProofWithSamePnDn) {
  ExpectOrder(PreferResolveMateOrCandidate, MakeCandidate(2, 0, 7, 0), MakeCandidate(1, 0, 7, 4));
}

TEST(PreferResolveMateOrCandidateTest, ShorterLengthThenFewerUnusedPiecesWins) {
  ExpectOrder(PreferResolveMateOrCandidate, MakeCandidate(2, 0, 7, 3), MakeCandidate(1, 0, 7, 5));

  auto few_unused = MakeCandidate(2, 0, 7, 3);
  auto many_unused = MakeCandidate(1, 0, 7, 3);
  few_unused.lookup.effective_unused = 1;
  many_unused.lookup.effective_unused = 4;
  ExpectOrder(PreferResolveMateOrCandidate, few_unused, many_unused);
}

// ANDの証明が消えた自局面の pv_move は、手数が同じなら resolved と指し手の種類より先に試す。手数は覆さない。
TEST(PreferResolveMateOrCandidateTest, OwnPvMoveWinsOnlyAmongEqualLengths) {
  auto pv_move = OrBase(2);
  auto capture = OrBase(1);
  pv_move.own_pv_move = true;
  capture.move_order_key.captured_piece_value = 9;
  ExpectOrder(PreferResolveMateOrCandidate, pv_move, capture);
  ExpectOrder(PreferTtPvOrCandidate, pv_move, capture);

  auto shorter = MakeCandidate(1, 0, 7, 3);
  auto longer_pv_move = MakeCandidate(2, 0, 7, 5);
  longer_pv_move.own_pv_move = true;
  ExpectOrder(PreferResolveMateOrCandidate, shorter, longer_pv_move);
}

TEST(PreferResolveMateOrCandidateTest, UnresolvedComesBeforeResolved) {
  auto resolved = OrBase(1);
  auto unresolved = OrBase(2);
  resolved.lookup.resolved = true;
  ExpectOrder(PreferResolveMateOrCandidate, unresolved, resolved);
  // 同じ並びを TT 由来の順序では逆にする（resolved を前へ出す）。
  ExpectOrder(PreferTtPvOrCandidate, resolved, unresolved);
}

TEST(PreferResolveMateOrCandidateTest, MoveKindTieBreaksFollowDeclaredPriority) {
  auto capture = OrBase(2);
  auto quiet = OrBase(1);
  capture.move_order_key.captured_piece_value = 3;
  ExpectOrder(PreferResolveMateOrCandidate, capture, quiet);

  auto high_capture = OrBase(2);
  auto low_capture_promote = OrBase(1);
  high_capture.move_order_key.captured_piece_value = 6;
  low_capture_promote.move_order_key.captured_piece_value = 1;
  low_capture_promote.move_order_key.is_promote = true;
  ExpectOrder(PreferResolveMateOrCandidate, high_capture, low_capture_promote);

  auto board = OrBase(2);
  auto drop = OrBase(1);
  drop.move_order_key.is_drop = true;
  ExpectOrder(PreferResolveMateOrCandidate, board, drop);

  auto promote = OrBase(2);
  auto plain = OrBase(1);
  promote.move_order_key.is_promote = true;
  ExpectOrder(PreferResolveMateOrCandidate, promote, plain);

  auto heavy_drop = OrBase(2);
  auto light_drop = OrBase(1);
  heavy_drop.move_order_key.is_drop = light_drop.move_order_key.is_drop = true;
  heavy_drop.move_order_key.dropped_piece_value = 7;
  light_drop.move_order_key.dropped_piece_value = 1;
  ExpectOrder(PreferResolveMateOrCandidate, heavy_drop, light_drop);
}

TEST(PreferResolveMateOrCandidateTest, SmallerMoveWinsWhenMoveKindMatches) {
  ExpectOrder(PreferResolveMateOrCandidate, OrBase(1), OrBase(2));
}

TEST(PreferResolveMateOrCandidateTest, IsIrreflexive) {
  const auto candidate = OrBase(1);
  EXPECT_FALSE(PreferResolveMateOrCandidate(candidate, candidate));
  EXPECT_FALSE(PreferTtPvOrCandidate(candidate, candidate));
}

// AND 側は dn を先に見る。OR 側（pn 先）と逆の順で、取り違えると玉方の最善手が入れ替わる。
TEST(PreferResolveMateAndCandidateTest, SmallerDnThenSmallerPnWins) {
  ExpectOrder(PreferResolveMateAndCandidate, MakeCandidate(2, 9, 1, 1), MakeCandidate(1, 1, 2, 1));
  ExpectOrder(PreferResolveMateAndCandidate, MakeCandidate(2, 1, 3, 9), MakeCandidate(1, 2, 3, 1));
}

TEST(PreferResolveMateAndCandidateTest, ProvenDefensesPreferLongerProof) {
  ExpectOrder(PreferResolveMateAndCandidate, MakeCandidate(2, 0, 7, 9), MakeCandidate(1, 0, 7, 3));
}

TEST(PreferResolveMateAndCandidateTest, UnprovenDefensesPreferShorterLength) {
  ExpectOrder(PreferResolveMateAndCandidate, MakeCandidate(2, 2, 7, 3), MakeCandidate(1, 2, 7, 9));
}

TEST(PreferResolveMateAndCandidateTest, FewerUnusedPiecesWinsWhenLengthMatches) {
  auto few_unused = MakeCandidate(2, 0, 7, 3);
  auto many_unused = MakeCandidate(1, 0, 7, 3);
  few_unused.lookup.effective_unused = 0;
  many_unused.lookup.effective_unused = 2;
  ExpectOrder(PreferResolveMateAndCandidate, few_unused, many_unused);
}

TEST(PreferResolveMateAndCandidateTest, ResolvedComesFirstUnlikeOrSide) {
  auto resolved = MakeCandidate(2, 0, 7, 3);
  auto unresolved = MakeCandidate(1, 0, 7, 3);
  resolved.lookup.resolved = true;
  ExpectOrder(PreferResolveMateAndCandidate, resolved, unresolved);
}

TEST(PreferResolveMateAndCandidateTest, HigherCaptureThenBoardReplyThenSmallerMoveWins) {
  const auto base = [](int id) { return MakeCandidate(id, 0, 7, 3); };

  auto high_capture = base(2);
  auto low_capture = base(1);
  high_capture.move_order_key.captured_piece_value = 6;
  low_capture.move_order_key.captured_piece_value = 1;
  ExpectOrder(PreferResolveMateAndCandidate, high_capture, low_capture);

  auto capture = base(2);
  auto quiet = base(1);
  capture.move_order_key.captured_piece_value = 3;
  ExpectOrder(PreferResolveMateAndCandidate, capture, quiet);

  auto board = base(2);
  auto drop = base(1);
  drop.move_order_key.is_drop = true;
  ExpectOrder(PreferResolveMateAndCandidate, board, drop);

  // 動かす駒、成る手、打つ駒は応手の順に使わない。
  auto light_drop = base(1);
  auto heavy_drop = base(2);
  light_drop.move_order_key.is_drop = heavy_drop.move_order_key.is_drop = true;
  light_drop.move_order_key.dropped_piece_value = 1;
  heavy_drop.move_order_key.dropped_piece_value = 7;
  ExpectOrder(PreferResolveMateAndCandidate, light_drop, heavy_drop);
  auto plain = base(1);
  auto promote = base(2);
  promote.move_order_key.is_promote = true;
  ExpectOrder(PreferResolveMateAndCandidate, plain, promote);
}

TEST(PreferResolveMateAndCandidateTest, IsIrreflexive) {
  const auto candidate = MakeCandidate(1, 0, 7, 3);
  EXPECT_FALSE(PreferResolveMateAndCandidate(candidate, candidate));
}

TEST(PreferResolveMateAndCandidateTest, SortPlacesCandidatesInDeclaredOrder) {
  std::vector<ResolveCandidate> candidates{MakeCandidate(1, 0, 7, 3), MakeCandidate(2, 2, 5, 1),
                                           MakeCandidate(3, 0, 7, 9), MakeCandidate(4, 0, 2, 1)};
  SortResolveCandidates(candidates, PreferResolveMateAndCandidate);
  ASSERT_EQ(candidates.size(), 4U);
  EXPECT_EQ(candidates[0].move, static_cast<Move>(4));
  EXPECT_EQ(candidates[1].move, static_cast<Move>(2));
  EXPECT_EQ(candidates[2].move, static_cast<Move>(3));
  EXPECT_EQ(candidates[3].move, static_cast<Move>(1));
}

TEST(DeferFarDropCheckTest, AddsOneUnitPerInterpositionSquareOnlyBelowOneUnit) {
  ::TestNode n{"4k4/9/9/9/9/9/9/9/K8 b R 1", NodeType::kOrNode};
  const auto drop_candidate = [&](const char* usi, PnDn pn) {
    auto candidate = MakeCandidate(1, pn, 1);
    candidate.move = USI::to_move(n.Pos(), usi);
    candidate.move_order_key = ResolveMateMoveOrderKeyFor(*n, candidate.move);
    DeferFarDropCheck(*n, candidate);
    return candidate.lookup.pn;
  };

  // 5b、5c、5d の3マスに合駒できる。
  EXPECT_EQ(drop_candidate("R*5e", 1), 1 + 3 * kPnDnUnit);
  EXPECT_EQ(drop_candidate("R*5b", 1), 1U);
  EXPECT_EQ(drop_candidate("R*5e", kPnDnUnit), kPnDnUnit);
  EXPECT_EQ(drop_candidate("R*5e", 0), 0U);
}

TEST(RestoreRetainedResolveCandidatesTest, WritesBackUpdatesAndMarksDroppedCandidatesRestored) {
  std::vector<ResolveCandidate> all{MakeCandidate(1, 1, 1), MakeCandidate(2, 1, 1), MakeCandidate(3, 1, 1)};
  std::vector<ResolveCandidate> retained{MakeCandidate(3, 0, 5, 4), MakeCandidate(1, 2, 8, 0)};
  retained[0].has_witness = true;

  RestoreRetainedResolveCandidates(retained, all);

  ASSERT_EQ(retained.size(), 3U);
  // 並びは all_candidates の元の順序へ戻り、retained にあった候補は更新値を持つ。
  EXPECT_EQ(retained[0].move, static_cast<Move>(1));
  EXPECT_EQ(retained[0].lookup.pn, 2U);
  EXPECT_EQ(retained[0].lookup.dn, 8U);
  EXPECT_FALSE(retained[0].shorten_restored);
  // 退けられていた候補だけに印が付く。
  EXPECT_EQ(retained[1].move, static_cast<Move>(2));
  EXPECT_TRUE(retained[1].shorten_restored);
  EXPECT_EQ(retained[2].move, static_cast<Move>(3));
  EXPECT_EQ(retained[2].lookup.pn, 0U);
  EXPECT_TRUE(retained[2].has_witness);
  EXPECT_FALSE(retained[2].shorten_restored);
}

TEST(RestoreRetainedResolveCandidatesTest, EarlierRestoredMarkSurvivesOnlyWhileCandidateStaysDropped) {
  std::vector<ResolveCandidate> all{MakeCandidate(1, 1, 1), MakeCandidate(2, 1, 1)};
  all[0].shorten_restored = true;
  all[1].shorten_restored = true;
  std::vector<ResolveCandidate> retained{MakeCandidate(2, 1, 1)};

  RestoreRetainedResolveCandidates(retained, all);

  ASSERT_EQ(retained.size(), 2U);
  EXPECT_TRUE(retained[0].shorten_restored);
  // retained 側にある候補は retained の値で上書きされるので、以前の印は引き継がない。
  EXPECT_FALSE(retained[1].shorten_restored);
}
}  // namespace komori::search
