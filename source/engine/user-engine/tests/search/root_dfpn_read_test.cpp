#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>

#include <gtest/gtest.h>
#include <search.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/engine/komoring_heights_root_retsq.hpp"
#include "komori/search/pv/budget/proof_limits.hpp"
#include "komori/search/pv/retsq_dfpn_table.hpp"
#include "komori/shogi/moves.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {

using memo_exact::RetSqDfpnTable;

/// 根を返却則で読む df-pn(`detail::RootDfpnRead`)の、期限、停止、メモリの扱い。
class RootDfpnReadTest : public testing::Test {
 protected:
  RootDfpnReadTest() {
    Search::Limits = Search::LimitsType{};
    tt_.Resize(1);
    // 根の読みは手順構築の中で行うので、engine は時計による停止を外してから呼ぶ。
    monitor_.SetClockIgnored(true);
  }
  ~RootDfpnReadTest() override { Search::Limits = old_limits_; }

  // 図巧20番。最初の証明は 43 手で、上限まで読んでも最短は決まらない。
  static constexpr const char* kHard = "3l+R4/1l1g5/2k1n4/1p+p2s3/4+r+B3/1G1s+p4/9/2N2+p3/9 b BGS2NPgs2l13p 1";
  static constexpr int kHardProofLen = 43;
  static constexpr RootDfpnReads kLightProofLimits = RootDfpnReadLimits({kHardProofLen, 0});
  static constexpr detail::ReadDeadline kNoDeadline = detail::ReadDeadline::max();
  static constexpr const char* kMateIn11 = "9/9/9/2R6/9/4B4/4+L4/4g1+P2/3Lkg3 b rb2g4s4n2l17p 1";

  Search::LimitsType old_limits_{Search::Limits};
  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeClock clock_{nodes_};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                         &stop_,
                         /*pv_interval_ms=*/1000,
                         /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                         std::numeric_limits<std::uint64_t>::max(),
                         /*num_threads=*/1,
                         [this] { return clock_.NowMs(); }};
  std::unique_ptr<SearchCore> core_{std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, 1, false)};
};

std::uint64_t ReadsOf(const detail::RootRetSqRead& read) {
  const std::string key = " reads=";
  return std::stoull(read.diag.substr(read.diag.find(key) + key.size()));
}

TEST_F(RootDfpnReadTest, ReadStopsAtDeadline) {
  ::TestNode n{kHard, NodeType::kOrNode};
  detail::RootDfpnRead read{*core_, kLightProofLimits};

  const auto deadline = monitor_.Now() + std::chrono::milliseconds{30};
  const auto first = read.Read(*n, kHardProofLen, deadline);
  EXPECT_GE(monitor_.Now(), deadline);
  EXPECT_LT(monitor_.Now(), deadline + std::chrono::milliseconds{20});
  ASSERT_TRUE(first.exhausted_floor.has_value());
  // 期限で止まった読みは、決まりにくさを表さない。
  EXPECT_FALSE(first.undecided);

  // 期限を過ぎていれば、時計を見たところで終わる。
  const auto second = read.Read(*n, kHardProofLen, deadline);
  EXPECT_LE(ReadsOf(second), 1024U);
  EXPECT_GE(second.exhausted_floor, first.exhausted_floor);
}

TEST_F(RootDfpnReadTest, ExternalStopEndsRead) {
  ::TestNode n{kHard, NodeType::kOrNode};
  detail::RootDfpnRead read{*core_, kLightProofLimits};
  stop_ = true;
  const auto stopped = read.Read(*n, kHardProofLen, kNoDeadline);
  EXPECT_TRUE(stopped.exhausted_floor.has_value());
  EXPECT_LE(ReadsOf(stopped), 1024U);
}

// 応手は 6a7b(6 手で詰む)と 6a5a(8 手で詰む)の 2 つである。
TEST_F(RootDfpnReadTest, ReadFloorNamesReplyThatLastsLonger) {
  ::TestNode n{"ls1kR4/3r4p/p1pp+B1+P2/4s1p2/1P7/P1P1P1P2/2BP1P1G1/3K3+s1/L3N4 w 3GS3NL5Pl 98", NodeType::kAndNode};
  detail::RootDfpnRead read{*core_, {10'000, 0}};
  const auto longer = read.ReadFloor(*n, 6, kNoDeadline);
  EXPECT_GT(longer.floor, 6) << longer.diag;
  EXPECT_EQ(USI::move(longer.reply), "6a5a") << longer.diag;
  EXPECT_EQ(read.ReadFloor(*n, 8, kNoDeadline).floor, 0);

  // 読みが尽きたら、下界は示せない。
  detail::RootDfpnRead cut{*core_, {1, 0}};
  EXPECT_EQ(cut.ReadFloor(*n, 6, kNoDeadline).floor, std::nullopt);
}

TEST_F(RootDfpnReadTest, TableCountsAgainstPvBudgetUntilDestroyed) {
  ::TestNode n{kHard, NodeType::kOrNode};
  const auto memory = core_->SharedPvMemoryBudget();
  std::optional<detail::RootDfpnRead> read;
  EXPECT_EQ(memory->Used(), 0U);
  read.emplace(*core_, RootDfpnReads{30'000, 0});
  EXPECT_EQ(memory->Used(), RetSqDfpnTable::kMinBytes);
  read->Read(*n, kHardProofLen, kNoDeadline);
  EXPECT_GT(memory->Used(), RetSqDfpnTable::kMinBytes);
  read.reset();
  EXPECT_EQ(memory->Used(), 0U);
}

// やねうら王 mate9-08#96747(9手詰)。手数を伸ばすと読みが約10倍ずつ増える。長い手数から問うと、最短を決めるのに
// 約9万読みかかる。
TEST_F(RootDfpnReadTest, SecondReadContinuesCutQuestionIfReadsGrowFast) {
  ::TestNode n{"1+R+Rsk2nl/2pg2gp1/p+B1p1pp2/8p/9/1pP3P2/P2P1PK1P/2S1G1S2/LN3G1NL b BSNL3Pp 59", NodeType::kOrNode};
  detail::RootDfpnRead read{*core_, {13'000, 20'000}};
  EXPECT_EQ(read.Read(*n, 23, kNoDeadline).exhausted_floor, 9);
  const auto second = read.Read(*n, 23, kNoDeadline);
  ASSERT_TRUE(second.line.has_value()) << second.diag;
  EXPECT_EQ(second.line->size(), 9U);
}

// 21手詰。手数を伸ばしても読みはあまり増えない。残りの問いは、長い手数からなら約1000読み、短い手数からなら約3500読みで
// 決まる。
TEST_F(RootDfpnReadTest, SecondReadAsksLongLengthsFirstIfReadsGrowSlowly) {
  ::TestNode n{"3+Ngk1g1/4sg3/4+S1P2/5+B3/9/9/9/9/9 b 2rbg2s3n4l17p 1", NodeType::kOrNode};
  detail::RootDfpnRead read{*core_, {31'700, 2'000}};
  EXPECT_EQ(read.Read(*n, 29, kNoDeadline).exhausted_floor, 19);
  const auto second = read.Read(*n, 29, kNoDeadline);
  ASSERT_TRUE(second.line.has_value()) << second.diag;
  EXPECT_EQ(second.line->size(), 21U);
}

// 上と同じ 21 手詰。2 回目の読みが途中で尽きても、それまでに証明より短く詰むと示していれば、その手数以内の手順を
// 取り出す。1 回目は短い手数から問うので、尽きても短く詰むと示していない。
TEST_F(RootDfpnReadTest, ExtractsLineOfLengthShownBeforeExhaustion) {
  ::TestNode n{"3+Ngk1g1/4sg3/4+S1P2/5+B3/9/9/9/9/9 b 2rbg2s3n4l17p 1", NodeType::kOrNode};
  detail::RootDfpnRead read{*core_, {31'700, 200}};
  EXPECT_TRUE(read.Read(*n, 29, kNoDeadline).exhausted_floor.has_value());
  EXPECT_TRUE(read.ExtractBoundLine(*n, kNoDeadline).diag.empty());

  EXPECT_TRUE(read.Read(*n, 29, kNoDeadline).exhausted_floor.has_value());
  const auto bound = read.ExtractBoundLine(*n, kNoDeadline);
  ASSERT_TRUE(bound.line.has_value()) << bound.diag;
  EXPECT_EQ(bound.line->size(), 21U);
}

// 15 手詰。手数を伸ばすと読みが急に増えるので、2 回目は 9 手の問いを続けて尽きる。最短を決めるには約 7 万読みかかるが、
// 長い手数からの問いは、続く 1000 読みの中で、19 手の証明より短い 17 手以内に詰むと示す。
TEST_F(RootDfpnReadTest, AsksLongLengthsAfterShortQuestionsRunOut) {
  ::TestNode n{"1+r5k1/4S1gn1/3sB1G1p/8N/9/9/9/9/9 b Br2g2s2n4l17p 1", NodeType::kOrNode};
  detail::RootDfpnRead read{*core_, {3'000, 1'000}};
  EXPECT_EQ(read.Read(*n, 19, kNoDeadline).exhausted_floor, 9);
  EXPECT_EQ(read.Read(*n, 19, kNoDeadline).exhausted_floor, 9);
  const auto bound = read.ExtractBoundLine(*n, kNoDeadline);
  ASSERT_TRUE(bound.line.has_value()) << bound.diag;
  EXPECT_EQ(bound.line->size(), 15U);
}

// 証明の手数が下界と同じなら、読まずに最短と分かる。手順は、証明を読み直して取り出す。
TEST_F(RootDfpnReadTest, ProofAtFloorNeedsNoRead) {
  ::TestNode n{kMateIn11, NodeType::kOrNode};
  detail::RootDfpnRead read{*core_, {800, 0}};
  const auto first = read.Read(*n, 19, kNoDeadline);
  EXPECT_EQ(first.exhausted_floor, 11);
  EXPECT_FALSE(first.line.has_value());
  const auto second = read.Read(*n, 11, kNoDeadline);
  EXPECT_EQ(ReadsOf(second), 0U);
  EXPECT_FALSE(second.exhausted_floor.has_value());
  ASSERT_TRUE(second.line.has_value());
  EXPECT_EQ(second.line->size(), 11U);
}

}  // namespace
}  // namespace komori::search
