#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/pv/resolve/resolve_mate_candidates.hpp"

namespace komori::search {
namespace {

// TT や局面を使わず、除外条件だけを固定する。candidate.move は識別用の番号である。
ResolveCandidate MakeCandidate(int id, PnDn pn, int child_len) {
  LookupEntry lookup;
  lookup.pn = pn;
  lookup.len = MateLen{static_cast<std::uint32_t>(child_len)};
  ResolveCandidate candidate{};
  candidate.move = static_cast<Move>(id);
  candidate.lookup = lookup;
  return candidate;
}

// 印のない proven 候補。valid_len は child_len+1 になる。
ResolveCandidate MakeValid(int id, int child_len) {
  return MakeCandidate(id, 0, child_len);
}

ResolveCandidate MakeInvalid(int id, PnDn pn, std::optional<int> branch_upper) {
  auto candidate = MakeCandidate(id, pn, 0);
  candidate.invalid_interposition = true;
  if (branch_upper) {
    candidate.fixed_capture =
        detail::FixedInterpositionCapture{MOVE_NONE, MateLen{static_cast<std::uint32_t>(*branch_upper)}};
  }
  return candidate;
}

bool Contains(const std::vector<ResolveCandidate>& candidates, int id) {
  return std::any_of(candidates.begin(), candidates.end(),
                     [&](const auto& candidate) { return candidate.move == static_cast<Move>(id); });
}

TEST(RemoveRedundantInterpositionsTest, KeepsCandidateWithoutFixedCapture) {
  std::vector<ResolveCandidate> candidates{MakeValid(1, 1), MakeInvalid(2, 0, std::nullopt)};
  RemoveRedundantInterpositions(candidates);
  EXPECT_TRUE(Contains(candidates, 2));
  EXPECT_EQ(candidates.size(), 2U);
}

TEST(RemoveRedundantInterpositionsTest, RemovesExactlyAtLengthSlackBoundary) {
  // valid_len = child_len+1 = 6 なので、除外の境界は 6+3 = 9 である。
  const int boundary = 6 + kRedundantInterpositionLengthSlack;
  std::vector<ResolveCandidate> candidates{MakeValid(1, 5), MakeInvalid(2, 0, boundary),
                                           MakeInvalid(3, 0, boundary + 1)};
  RemoveRedundantInterpositions(candidates);
  EXPECT_TRUE(Contains(candidates, 1));
  EXPECT_FALSE(Contains(candidates, 2));
  EXPECT_TRUE(Contains(candidates, 3));
}

TEST(RemoveRedundantInterpositionsTest, WithoutValidCandidateOnlyImmediateCaptureIsRemoved) {
  // 印のない proven 候補がなければ valid_len は 0 で、即時捕獲（上界 2）だけがしきい値内に入る。
  const int slack = kRedundantInterpositionLengthSlack;
  std::vector<ResolveCandidate> candidates{MakeInvalid(1, 0, 2), MakeInvalid(2, 0, slack), MakeInvalid(3, 0, slack + 1),
                                           MakeInvalid(4, 0, 4)};
  RemoveRedundantInterpositions(candidates);
  EXPECT_FALSE(Contains(candidates, 1));
  EXPECT_FALSE(Contains(candidates, 2));
  EXPECT_TRUE(Contains(candidates, 3));
  EXPECT_TRUE(Contains(candidates, 4));
}

TEST(RemoveRedundantInterpositionsTest, AllCandidatesCanBeRemoved) {
  std::vector<ResolveCandidate> candidates{MakeInvalid(1, 0, 2), MakeInvalid(2, 0, 2)};
  RemoveRedundantInterpositions(candidates);
  EXPECT_TRUE(candidates.empty());
}

TEST(RemoveRedundantInterpositionsTest, InferredDropMateStillRequiresFixedCapture) {
  auto without_capture = MakeInvalid(1, 1, std::nullopt);
  without_capture.inferred_drop_mate = true;
  auto with_capture = MakeInvalid(2, 1, 2);
  with_capture.inferred_drop_mate = true;
  auto without_inference = MakeInvalid(3, 1, 2);
  std::vector<ResolveCandidate> candidates{MakeValid(4, 1), without_capture, with_capture, without_inference};
  RemoveRedundantInterpositions(candidates);
  EXPECT_TRUE(Contains(candidates, 1));
  EXPECT_FALSE(Contains(candidates, 2));
  EXPECT_TRUE(Contains(candidates, 3));
}

TEST(RemoveRedundantInterpositionsTest, KeepsCandidateWithoutInterpositionMark) {
  auto candidate = MakeValid(2, 1);
  candidate.fixed_capture = detail::FixedInterpositionCapture{MOVE_NONE, MateLen{2}};
  std::vector<ResolveCandidate> candidates{MakeValid(1, 1), candidate};
  RemoveRedundantInterpositions(candidates);
  EXPECT_EQ(candidates.size(), 2U);
}

TEST(RemoveRedundantInterpositionsTest, ReportsInvalidDropRemoval) {
  auto drop = MakeInvalid(1, 0, 2);
  std::vector<ResolveCandidate> candidates{MakeValid(2, 1), drop};
  const auto result = RemoveRedundantInterpositions(candidates);
  EXPECT_TRUE(result.invalid_drop_removed);
  EXPECT_FALSE(Contains(candidates, 1));
}

TEST(RemoveRedundantInterpositionsTest, AirDropUsesKeptAdjacentDropLength) {
  // valid_len = 4。玉の隣の無効合(上界 12 > 4+3)は残り、その手数 10 が空中の合の基準 A になる。
  auto adjacent = MakeInvalid(2, 0, 12);
  adjacent.lookup.len = MateLen{9};
  adjacent.adjacent_drop = true;
  auto air = MakeInvalid(3, 0, 12);
  air.lookup.len = MateLen{11};
  air.air_drop = true;
  auto ground = MakeInvalid(4, 0, 12);
  ground.lookup.len = MateLen{11};
  std::vector<ResolveCandidate> candidates{MakeValid(1, 3), adjacent, air, ground};
  RemoveRedundantInterpositions(candidates);
  EXPECT_TRUE(Contains(candidates, 2));
  EXPECT_FALSE(Contains(candidates, 3));
  EXPECT_TRUE(Contains(candidates, 4));
}

TEST(RemoveRedundantInterpositionsTest, RemovedAdjacentDropDoesNotRaiseAirBase) {
  auto adjacent = MakeInvalid(2, 0, 6);
  adjacent.lookup.len = MateLen{9};
  adjacent.adjacent_drop = true;
  auto air = MakeInvalid(3, 0, 12);
  air.lookup.len = MateLen{11};
  air.air_drop = true;
  std::vector<ResolveCandidate> candidates{MakeValid(1, 3), adjacent, air};
  RemoveRedundantInterpositions(candidates);
  EXPECT_FALSE(Contains(candidates, 2));
  EXPECT_TRUE(Contains(candidates, 3));
}

TEST(LongRepliesRemovedOnlyByAdjacentDropsTest, TrueWhenAdjacentLengthAloneRemovesAirDrop) {
  auto adjacent = MakeInvalid(2, 0, 12);
  adjacent.lookup.len = MateLen{9};
  adjacent.adjacent_drop = true;
  auto air = MakeInvalid(3, 0, 12);
  air.lookup.len = MateLen{11};
  air.air_drop = true;
  const std::vector<ResolveCandidate> candidates{air, adjacent, MakeValid(1, 3)};
  EXPECT_TRUE(LongRepliesRemovedOnlyByAdjacentDrops(candidates, MateLen{11}));
  // 玉の隣の打合は残るので、その組まで含めると値はそこで決まる。
  EXPECT_FALSE(LongRepliesRemovedOnlyByAdjacentDrops(candidates, MateLen{9}));
}

TEST(LongRepliesRemovedOnlyByAdjacentDropsTest, FalseWhenAirDropIsKeptOrRemovedByValidReply) {
  auto air = MakeInvalid(2, 0, 12);
  air.lookup.len = MateLen{11};
  air.air_drop = true;
  EXPECT_FALSE(LongRepliesRemovedOnlyByAdjacentDrops({air, MakeValid(1, 3)}, MateLen{11}));
  EXPECT_FALSE(LongRepliesRemovedOnlyByAdjacentDrops({air, MakeValid(1, 9)}, MateLen{11}));
}

TEST(LongRepliesRemovedOnlyByAdjacentDropsTest, FalseWhenAnotherLongReplyIsKept) {
  auto adjacent = MakeInvalid(2, 0, 12);
  adjacent.lookup.len = MateLen{9};
  adjacent.adjacent_drop = true;
  auto air = MakeInvalid(3, 0, 12);
  air.lookup.len = MateLen{11};
  air.air_drop = true;
  auto kept = MakeInvalid(4, 0, 14);
  kept.lookup.len = MateLen{11};
  EXPECT_FALSE(LongRepliesRemovedOnlyByAdjacentDrops({air, kept, adjacent, MakeValid(1, 3)}, MateLen{11}));
}

TEST(RemoveRedundantInterpositionsTest, ValidAirDropDoesNotRaiseAdjacentBase) {
  auto air = MakeValid(1, 7);
  air.air_drop = true;
  auto adjacent = MakeInvalid(2, 0, 8);
  adjacent.lookup.len = MateLen{7};
  adjacent.adjacent_drop = true;
  std::vector<ResolveCandidate> candidates{air, adjacent, MakeValid(3, 1)};
  RemoveRedundantInterpositions(candidates);
  EXPECT_TRUE(Contains(candidates, 2));
}

}  // namespace
}  // namespace komori::search
