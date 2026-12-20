#include <atomic>
#include <cstdint>
#include <limits>
#include <string>

#include <gtest/gtest.h>

#include "komori/search/monitor/search_monitor.hpp"
#include "komori/search/pv/budget/work_budget.hpp"
#include "komori/search/pv/repair/one_level_proof.hpp"

namespace komori::search {
namespace {
class PvWorkBudgetTest : public ::testing::Test {};

TEST(PvWorkBudgetShareTest, NodeAndCallLimitsStopAtTheirExactBoundary) {
  const auto limit = PvWorkBudget::Share::Window(100, 20, 10, 5);
  EXPECT_FALSE(limit.Reached(100, 20));
  EXPECT_FALSE(limit.Reached(109, 24));
  EXPECT_TRUE(limit.Reached(110, 24));
  EXPECT_TRUE(limit.Reached(109, 25));
  EXPECT_TRUE(limit.Reached(99, 20));
  EXPECT_TRUE(limit.Reached(100, 19));
  EXPECT_TRUE(PvWorkBudget::Share::Window(100, 20, 0, 5).Reached(100, 20));
  EXPECT_TRUE(PvWorkBudget::Share::Window(100, 20, 10, 0).Reached(100, 20));
  const auto max = std::numeric_limits<std::uint64_t>::max();
  EXPECT_FALSE(PvWorkBudget::Share::Window(max - 2, max - 2, 3, 3).Reached(max, max));
}

TEST_F(PvWorkBudgetTest, ConfigurationRejectsMalformedOrAmbiguousLimits) {
  for (const auto text : {"unknown=1", "pv_nodes=1,pv_nodes=2", "pv_nodes=-1", "pv_nodes=+1",
                          "pv_nodes=", "pv_nodes=18446744073709551616", "pv_nodes=1,", ",pv_nodes=1",
                          "pv_nodes=1,,live_bytes=1", "pv_nodes=1x", "pv_nodes= 1", "pv_nodes"}) {
    EXPECT_FALSE(PvWorkBudget::Config{text}.good) << text;
  }
  EXPECT_TRUE(PvWorkBudget::Config{}.good);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kFinalShortenCalls), 100000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kFinalizationNodes), 1000000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kEqualDefenseNodes), 6000000U);
  EXPECT_EQ(PvWorkBudget::EqualDefenseAttemptLimit(0, 0), 0U);
  EXPECT_EQ(PvWorkBudget::EqualDefenseAttemptLimit(6000000, 0), 3000000U);
  EXPECT_EQ(PvWorkBudget::EqualDefenseAttemptLimit(6000000, 4100000), 1900000U);
  EXPECT_EQ(PvWorkBudget::EqualDefenseAttemptLimit(6000000, 6000001), 0U);
  const PvWorkBudget::Config separate{"finalization_nodes=7,equal_defense_nodes=9"};
  ASSERT_TRUE(separate.good);
  EXPECT_EQ(separate.Get(PvLimit::kFinalizationNodes), 7U);
  EXPECT_EQ(separate.Get(PvLimit::kEqualDefenseNodes), 9U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kNarrowDefenseNodes), 500000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kNarrowDefenseCalls), 200000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kNarrowDefenseSessionNodes), 2000000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kWideDefenseNodes), 2000000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kWideDefenseSessionNodes), 8000000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kUnknownProbeNodes), 2000000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kDetourNodes), 16000000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kDetourSessionNodes), 32000000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kFallbackShortenNodes), 4000000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kSeedWitnessNodes), 16000000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kOptionalCompletedNodes), 6000000U);
  EXPECT_EQ(PvWorkBudget::Config{}.Get(PvLimit::kPvTotalNodes), 76000000U);
  const PvWorkBudget::Config final_shorten{"final_shorten_calls=1,pv_total_nodes=12345"};
  ASSERT_TRUE(final_shorten.good);
  EXPECT_EQ(final_shorten.Get(PvLimit::kFinalShortenCalls), 1U);
  EXPECT_EQ(final_shorten.Get(PvLimit::kPvTotalNodes), 12345U);
  const PvWorkBudget::Config config{"pv_nodes=0,repair_nodes=18446744073709551615"};
  ASSERT_TRUE(config.good);
  EXPECT_EQ(config.Get(PvLimit::kPvNodes), 0U);
  EXPECT_EQ(config.Get(PvLimit::kRepairNodes), std::numeric_limits<std::uint64_t>::max());
  std::size_t node_names = 0;
  for (const auto& item : config.values) {
    node_names += item.nodes;
  }
  EXPECT_EQ(node_names, 26U);
}

TEST_F(PvWorkBudgetTest, NestedScopesUseFrozenSettingsAndOuterCounterOrigin) {
  EXPECT_FALSE(PvWorkBudget::Active());
  {
    PvWorkBudget::Scope outer{1000, "pv_nodes=10,repair_nodes=7"};
    ASSERT_TRUE(outer.Owner());
    EXPECT_EQ(PvWorkBudget::Spent(1004), 4U);
    EXPECT_EQ(PvWorkBudget::Remaining(1004), 6U);
    {
      PvWorkBudget::Scope nested{1005, "pv_nodes=100,repair_nodes=99"};
      EXPECT_FALSE(nested.Owner());
      EXPECT_EQ(PvWorkBudget::Get(PvLimit::kRepairNodes), 7U);
      EXPECT_EQ(PvWorkBudget::Remaining(1007), 3U);
    }
    EXPECT_EQ(PvWorkBudget::Remaining(1010), 0U);
    EXPECT_EQ(PvWorkBudget::Remaining(999), 0U);
  }
  EXPECT_FALSE(PvWorkBudget::Active());
  PvWorkBudget::Scope next{1000, "pv_nodes=100,repair_nodes=99"};
  EXPECT_EQ(PvWorkBudget::Remaining(1007), 93U);
}

// 除いた node 数は最外 scope の pv_nodes に数えない。
TEST_F(PvWorkBudgetTest, ExcludedNodesDoNotCountTowardOuterScope) {
  PvWorkBudget::Scope outer{1000, "pv_nodes=10"};
  {
    PvWorkBudget::Scope nested{1002};
    PvWorkBudget::Exclude(5);
  }
  EXPECT_EQ(PvWorkBudget::Spent(1009), 4U);
  EXPECT_EQ(PvWorkBudget::Remaining(1009), 6U);
}

// 手順構築全体の node 上限は最外 scope で固定され、入れ子・Exclude・EnsureRemaining で緩まない。
TEST_F(PvWorkBudgetTest, TotalNodeBudgetStaysFixedAcrossNestedScopesAndWorkAdjustments) {
  EXPECT_FALSE(PvWorkBudget::TotalActive());
  {
    PvWorkBudget::TotalScope outer_total{1000, 100};
    ASSERT_TRUE(outer_total.Owner());
    EXPECT_TRUE(PvWorkBudget::TotalActive());
    EXPECT_EQ(PvWorkBudget::TotalLimit(), 100U);
    EXPECT_EQ(PvWorkBudget::TotalSpent(1040), 40U);
    EXPECT_EQ(PvWorkBudget::TotalRemaining(1040), 60U);
    EXPECT_FALSE(PvWorkBudget::TotalExhausted(1099));
    EXPECT_TRUE(PvWorkBudget::TotalExhausted(1100));
    {
      PvWorkBudget::TotalScope inner_total{1050, 99999};
      EXPECT_FALSE(inner_total.Owner());
      EXPECT_EQ(PvWorkBudget::TotalLimit(), 100U);
      EXPECT_EQ(PvWorkBudget::TotalRemaining(1080), 20U);
      PvWorkBudget::Scope work{1000, "pv_nodes=50"};
      PvWorkBudget::Exclude(30);
      PvWorkBudget::EnsureRemaining(1090, 500);
      EXPECT_EQ(PvWorkBudget::TotalRemaining(1090), 10U);
      EXPECT_TRUE(PvWorkBudget::TotalExhausted(1100));
    }
    EXPECT_EQ(PvWorkBudget::TotalRemaining(999), 0U);
  }
  EXPECT_FALSE(PvWorkBudget::TotalActive());
}

// 総枠を広げるのは EnsureTotalRemaining だけで、診断設定で総枠を明示したときは広げない。
TEST_F(PvWorkBudgetTest, EnsureTotalRemainingWidensOnlyUnsuppliedTotalLimit) {
  {
    PvWorkBudget::TotalScope total{1000, 100};
    PvWorkBudget::Scope work{1000, "pv_nodes=50"};
    PvWorkBudget::EnsureTotalRemaining(1090, 500);
    EXPECT_EQ(PvWorkBudget::TotalRemaining(1090), 500U);
    PvWorkBudget::EnsureTotalRemaining(1090, 20);
    EXPECT_EQ(PvWorkBudget::TotalRemaining(1090), 500U);
  }
  {
    PvWorkBudget::TotalScope total{1000, 100};
    PvWorkBudget::Scope work{1000, "pv_total_nodes=100"};
    PvWorkBudget::EnsureTotalRemaining(1090, 500);
    EXPECT_EQ(PvWorkBudget::TotalRemaining(1090), 10U);
  }
}

TEST_F(PvWorkBudgetTest, TotalReserveScopeHoldsBackTailUntilReleased) {
  {
    PvWorkBudget::TotalReserveScope no_total{30};
  }
  EXPECT_FALSE(PvWorkBudget::TotalActive());
  PvWorkBudget::TotalScope total{1000, 100};
  {
    PvWorkBudget::TotalReserveScope reserve{30};
    EXPECT_EQ(PvWorkBudget::TotalLimit(), 70U);
    EXPECT_TRUE(PvWorkBudget::TotalExhausted(1070));
  }
  EXPECT_EQ(PvWorkBudget::TotalRemaining(1070), 30U);
  {
    PvWorkBudget::TotalReserveScope reserve{500};
    EXPECT_EQ(PvWorkBudget::TotalLimit(), 0U);
  }
  EXPECT_EQ(PvWorkBudget::TotalLimit(), 100U);
}

TEST_F(PvWorkBudgetTest, AbsoluteNodeEndSaturatesInsteadOfWrapping) {
  constexpr auto max = std::numeric_limits<std::uint64_t>::max();
  EXPECT_EQ(PvWorkBudget::End(100, 20), 120U);
  EXPECT_EQ(PvWorkBudget::End(max - 10, 20), max);
}

TEST_F(PvWorkBudgetTest, OneLevelKeepsReadAndNodeReservationWithNoClockBudget) {
  PvWorkBudget::Scope scope{0};
  std::uint64_t now = 100000, nodes = 0;
  bool keep = true;
  PvOneLevelBudget budget{[&] { return keep; }, [&] { return now; }, [&] { return nodes; }, 0, 100, 20};
  ASSERT_TRUE(budget.Reserve(10, 20, 0));
  budget.SetPhase(PvOneLevelBudget::Phase::kAcquire);
  ASSERT_TRUE(budget.SetAcquireSlice(5, 10, 0));
  now += 100000;
  for (unsigned i = 0; i < 5; ++i) {
    EXPECT_TRUE(budget.Read());
  }
  EXPECT_FALSE(budget.Read());
  budget.SetPhase(PvOneLevelBudget::Phase::kFinalize);
  EXPECT_TRUE(budget.Read());
  nodes = 100;
  EXPECT_FALSE(budget.Checkpoint());
  keep = false;
  EXPECT_FALSE(budget.Checkpoint());
}

TEST_F(PvWorkBudgetTest, ReplayIgnoresCapturedClockButKeepsNodeLimitAndStop) {
  std::uint64_t now = 0;
  std::atomic_uint64_t nodes{100};
  std::atomic_bool stop{false};
  NodeCounters counters{&nodes};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counters}, &stop, 1, 0, 1, 102, 1, [&] { return now; }};
  now = 10000;
  ASSERT_TRUE(monitor.ShouldStop(0, true));
  ASSERT_NE(monitor.StopReason() & kTimeLimit, 0U);
  monitor.SetReplayWorkOnly(true);
  EXPECT_EQ(monitor.StopReason(), kNone);
  EXPECT_FALSE(monitor.ShouldStop(0, true));
  nodes = 102;
  EXPECT_TRUE(monitor.ShouldStop(0, true));
  EXPECT_NE(monitor.StopReason() & kNodeLimit, 0U);
  monitor.SetReplayWorkOnly(true);
  EXPECT_NE(monitor.StopReason() & kNodeLimit, 0U);

  nodes = 0;
  SearchMonitor stopped{Span<std::atomic_uint64_t*>{counters}, &stop, 1, 0, 1, 102, 1, [&] { return now; }};
  stopped.SetReplayWorkOnly(true);
  stop = true;
  EXPECT_TRUE(stopped.ShouldStop(0));
  EXPECT_NE(stopped.StopReason() & kThreadsStop, 0U);
}
}  // namespace
}  // namespace komori::search
