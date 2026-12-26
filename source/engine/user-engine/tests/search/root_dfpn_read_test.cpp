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
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                         &stop_,
                         /*pv_interval_ms=*/1000,
                         /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                         std::numeric_limits<std::uint64_t>::max(),
                         /*num_threads=*/1};
  std::unique_ptr<SearchCore> core_{std::make_unique<SearchCore>(monitor_, tt_, root_moves_, 0, false, 1, false)};
};

std::uint64_t ReadsOf(const detail::RootRetSqRead& read) {
  const std::string key = " reads=";
  return std::stoull(read.diag.substr(read.diag.find(key) + key.size()));
}

TEST_F(RootDfpnReadTest, ReadStopsAtDeadline) {
  using Clock = std::chrono::steady_clock;
  ::TestNode n{kHard, NodeType::kOrNode};
  detail::RootDfpnRead read{*core_, kLightProofLimits};

  const auto deadline = Clock::now() + std::chrono::milliseconds{30};
  const auto first = read.Read(*n, kHardProofLen, deadline);
  EXPECT_GE(Clock::now(), deadline);
  EXPECT_LT(Clock::now(), deadline + std::chrono::milliseconds{300});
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
