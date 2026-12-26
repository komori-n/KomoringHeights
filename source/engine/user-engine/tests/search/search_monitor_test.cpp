#include "komori/search/monitor/search_monitor.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>

#include <gtest/gtest.h>
#include <misc.h>
#include <search.h>

#include "komori/search/monitor/node_counter.hpp"
#include "komori/search/monitor/search_monitor_defs.hpp"

namespace komori::search {
namespace {

class NodeCounterTest : public ::testing::Test {
 protected:
  NodeCounterTest() : counter{Span<std::atomic_uint64_t*>{node_counters}, [this] { return now; }} {}

  void SetUp() override { counter.Start(); }

  void SetCurrent(std::int64_t elapsed_ms, std::uint64_t move_count) {
    now = NodeCounter::Clock::time_point{std::chrono::milliseconds{elapsed_ms}};
    nodes.store(move_count, std::memory_order_relaxed);
  }

  void RecordSnapshot(std::int64_t elapsed_ms, std::uint64_t move_count) {
    SetCurrent(elapsed_ms, move_count);
    counter.RecordSnapshot();
  }

  std::atomic_uint64_t nodes{0};
  NodeCounters node_counters{&nodes};
  NodeCounter::Clock::time_point now{};
  NodeCounter counter;
};

bool PollUntilStop(SearchMonitor& monitor) {
  constexpr std::uint32_t kMaxPolls = 4096;
  for (std::uint32_t i = 0; i < kMaxPolls; ++i) {
    if (monitor.ShouldStop(0)) {
      return true;
    }
  }
  return false;
}

struct NpmsecScope {
  NpmsecScope() : saved{Search::Limits.npmsec} { Search::Limits.npmsec = 0; }

  ~NpmsecScope() { Search::Limits.npmsec = saved; }

  TimePoint saved;
};

}  // namespace

// 証明の修復は `ConstructPv` の予算 scope の外で読むので、手順構築の区間だけでも表示する。
TEST(SearchMonitorTest, PvPhaseScopeEnablesProgressOutsidePvBudgetScope) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counters{&nodes};
  std::uint64_t now = 0;
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counters},
                        nullptr,
                        100,
                        std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(),
                        1,
                        [&now] { return now; }};
  int printed = 0;
  bool walk_allowed = true;
  monitor.SetPvProgress([&] {
    ++printed;
    walk_allowed = monitor.CanWalkTt();
  });
  const auto tick = [&] {
    now += 100;
    for (int i = 0; i < 4096; ++i) {
      monitor.TickPvProgress(0);
    }
  };

  tick();
  EXPECT_EQ(printed, 0);
  {
    const SearchMonitor::PvPhaseScope pv_phase{monitor};
    tick();
    EXPECT_GT(printed, 0);
    EXPECT_FALSE(walk_allowed);
  }
  const int printed_in_phase = printed;
  tick();
  EXPECT_EQ(printed, printed_in_phase);
}

TEST(SearchMonitorTest, BlockingProgressPrintsOnFirstCallAfterIntervalWithoutTtWalk) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counters{&nodes};
  std::uint64_t now = 0;
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counters},
                        nullptr,
                        100,
                        std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(),
                        1,
                        [&now] { return now; }};
  int printed = 0;
  bool walk_allowed = true;
  monitor.SetPvProgress([&] {
    ++printed;
    walk_allowed = monitor.CanWalkTt();
  });

  now = 100;
  monitor.TickBlockingProgress(1);
  EXPECT_EQ(printed, 0);
  monitor.TickBlockingProgress(0);
  EXPECT_EQ(printed, 1);
  EXPECT_FALSE(walk_allowed);
  EXPECT_TRUE(monitor.CanWalkTt());
}

TEST(SearchMonitorTest, ReportsExplicitNodeLimit) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counters{&nodes};
  SearchMonitor finite{Span<std::atomic_uint64_t*>{counters}, nullptr, 0,
                       std::numeric_limits<TimePoint>::max(), 100,     1};
  SearchMonitor unlimited{Span<std::atomic_uint64_t*>{counters},     nullptr, 0, std::numeric_limits<TimePoint>::max(),
                          std::numeric_limits<std::uint64_t>::max(), 1};
  EXPECT_TRUE(finite.HasNodeLimit());
  EXPECT_FALSE(unlimited.HasNodeLimit());
}

TEST(SearchMonitorTest, PvWorkStatusDistinguishesInternalFailureFromExternalStops) {
  EXPECT_STREQ(PvWorkStatus(true, kNone), "completed");
  EXPECT_STREQ(PvWorkStatus(true, kThreadsStop), "user_stop");
  EXPECT_STREQ(PvWorkStatus(true, kTimeLimit), "explicit_time_limit");
  EXPECT_STREQ(PvWorkStatus(true, kNodeLimit), "explicit_node_limit");
  EXPECT_STREQ(PvWorkStatus(true, kSolutionFound), "completed");
  EXPECT_STREQ(PvWorkStatus(false, kNone), "invalid_configuration");
  EXPECT_STREQ(PvWorkStatus(true, kPvIntegrityFailure), "internal_error");
  EXPECT_STREQ(PvWorkStatus(false, kPvIntegrityFailure | kThreadsStop | kTimeLimit), "internal_error");
}

TEST(SearchMonitorTest, PvStopPollingPrintsFromNestedWorkOnlyOnMainThread) {
  for (const std::uint64_t interval : {0, 1000}) {
    std::atomic_uint64_t nodes{0};
    NodeCounters counters{&nodes};
    std::uint64_t now = 0;
    SearchMonitor monitor{Span<std::atomic_uint64_t*>{counters},
                          nullptr,
                          interval,
                          std::numeric_limits<TimePoint>::max(),
                          std::numeric_limits<std::uint64_t>::max(),
                          2,
                          [&now] { return now; }};
    unsigned writes = 0;
    monitor.SetPvProgress([&writes] { ++writes; });
    const auto poll = [&](std::uint32_t thread_id) {
      for (unsigned i = 0; i < 4096; ++i) {
        EXPECT_FALSE(monitor.ShouldStop(thread_id));
      }
    };
    now = 1000;
    poll(0);
    EXPECT_EQ(writes, 0U);
    {
      PvWorkBudget::Scope work{0};
      poll(1);
      EXPECT_EQ(writes, 0U);
      poll(0);
      EXPECT_EQ(writes, interval == 0 ? 0U : 1U);
      poll(0);
      EXPECT_EQ(writes, interval == 0 ? 0U : 1U);
      {
        PvWorkBudget::Scope nested{0};
        now = 2000;
        poll(0);
        EXPECT_EQ(writes, interval == 0 ? 0U : 2U);
      }
    }
    now = 3000;
    poll(0);
    EXPECT_EQ(writes, interval == 0 ? 0U : 2U);
    EXPECT_EQ(monitor.StopReason(), kNone);
  }
}

TEST(SearchMonitorTest, TickPvProgressPrintsWithoutStopPolling) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counters{&nodes};
  std::uint64_t now = 0;
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counters},
                        nullptr,
                        1000,
                        std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(),
                        1,
                        [&now] { return now; }};
  unsigned writes = 0;
  monitor.SetPvProgress([&writes] { ++writes; });
  const auto tick = [&monitor](std::uint32_t thread_id) {
    for (unsigned i = 0; i < 4096; ++i) {
      monitor.TickPvProgress(thread_id);
    }
  };
  now = 1000;
  tick(0);
  EXPECT_EQ(writes, 0U);
  PvWorkBudget::Scope work{0};
  tick(1);
  EXPECT_EQ(writes, 0U);
  tick(0);
  EXPECT_EQ(writes, 1U);
  now = 2000;
  tick(0);
  EXPECT_EQ(writes, 2U);
}

TEST(SearchMonitorTest, RemainingTimeUsesStopClockAndDoesNotStopOrExtend) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counters{&nodes};
  std::uint64_t now = 1000;
  SearchMonitor monitor{
      Span<std::atomic_uint64_t*>{counters}, nullptr, 0, 5000, std::numeric_limits<std::uint64_t>::max(), 1, [&now] {
        return now;
      }};
  EXPECT_EQ(monitor.RemainingMs(0), 5000);
  now = 4000;
  EXPECT_EQ(monitor.RemainingMs(0), 2000);
  EXPECT_EQ(monitor.StopReason(), kNone);
  now = 7000;
  EXPECT_EQ(monitor.RemainingMs(0), 0);
  EXPECT_EQ(monitor.StopReason(), kNone);
  monitor.ExtendTimeLimit(2000);
  EXPECT_EQ(monitor.RemainingMs(0), 2000);
}

TEST_F(NodeCounterTest, NpsUsesElapsedTimeBeforeHistoryFills) {
  for (std::int64_t i = 1; i <= 15; ++i) {
    RecordSnapshot(i, static_cast<std::uint64_t>(i) * 100);
  }

  SetCurrent(20, 2100);
  EXPECT_EQ(counter.Nps(), 105000);
}

TEST_F(NodeCounterTest, NpsUsesNormalHistoryDuration) {
  for (std::int64_t i = 0; i < 16; ++i) {
    RecordSnapshot(5 + i, static_cast<std::uint64_t>(i + 1) * 100);
  }

  SetCurrent(25, 2100);
  EXPECT_EQ(counter.Nps(), 100000);
}

TEST_F(NodeCounterTest, NpsReturnsZeroForNonPositiveHistoryDuration) {
  for (std::uint64_t i = 1; i <= 16; ++i) {
    RecordSnapshot(10, i * 100);
  }

  SetCurrent(10, 1700);
  EXPECT_EQ(counter.Nps(), 0);

  SetCurrent(9, 1800);
  EXPECT_EQ(counter.Nps(), 0);
}

TEST_F(NodeCounterTest, NpsUsesWrappedHistory) {
  RecordSnapshot(2, 50);
  RecordSnapshot(4, 500);
  for (std::int64_t i = 2; i < 17; ++i) {
    RecordSnapshot(4 + i, 500 + static_cast<std::uint64_t>(i - 1) * 100);
  }

  SetCurrent(24, 2500);
  EXPECT_EQ(counter.Nps(), 100000);
}

TEST_F(NodeCounterTest, AggregatesPerThreadCounters) {
  std::atomic_uint64_t thread0_nodes{100};
  std::atomic_uint64_t thread1_nodes{200};
  std::array<std::atomic_uint64_t*, 2> nodes{&thread0_nodes, &thread1_nodes};
  NodeCounter::Clock::time_point now{};
  NodeCounter counter{Span<std::atomic_uint64_t*>{nodes}, [&now] { return now; }};
  counter.Start();

  now = NodeCounter::Clock::time_point{std::chrono::milliseconds{10}};
  EXPECT_EQ(counter.NodeCount(), 300U);
  EXPECT_EQ(counter.Nps(), 30000U);
}

TEST(NodeCounterReplayTest, PreservesSavedThreadCountsAndTracksOnlyTheActiveFront) {
  std::atomic_uint64_t first{100}, second{200}, third{300};
  NodeCounters counters{&first, &second, &third};
  NodeCounter counter{Span<std::atomic_uint64_t*>{counters}};
  counter.Start();
  EXPECT_EQ(counter.NodeCount(), 600U);
  counter.SetReplayFrontOnly(true);
  EXPECT_EQ(counter.NodeCount(), 600U);
  first = 107;
  EXPECT_EQ(counter.NodeCount(), 607U);
  EXPECT_EQ(second.load(), 200U);
  EXPECT_EQ(third.load(), 300U);
  EXPECT_EQ(counter.ThreadCounter(2), &third);
  counter.SetReplayFrontOnly(false);
  second = 209;
  EXPECT_EQ(counter.NodeCount(), 616U);
}

TEST(NodeCounterReplayTest, NewSearchRestoresAllThreadAggregation) {
  std::atomic_uint64_t first{10}, second{20};
  NodeCounters counters{&first, &second};
  NodeCounter counter{Span<std::atomic_uint64_t*>{counters}};
  counter.Start();
  counter.SetReplayFrontOnly(true);
  first = 15;
  EXPECT_EQ(counter.NodeCount(), 35U);
  counter.Start();
  second = 25;
  EXPECT_EQ(counter.NodeCount(), 40U);
}

TEST(SearchMonitorTest, NodeLimitStopsWithoutPeriodicAlarmTick) {
  std::atomic_uint64_t nodes{334};
  NodeCounters node_counters{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{node_counters}, &stop, 0,
                        std::numeric_limits<TimePoint>::max(),      334,   1};

  EXPECT_TRUE(monitor.ShouldStop(0));
  EXPECT_NE(monitor.StopReason() & kNodeLimit, 0U);
  EXPECT_EQ(monitor.StopReason() & kTimeLimit, 0U);
}

TEST(SearchMonitorTest, NodeLimitSumsPerThreadCounters) {
  std::atomic_uint64_t thread0_nodes{200};
  std::atomic_uint64_t thread1_nodes{200};
  std::array<std::atomic_uint64_t*, 2> nodes{&thread0_nodes, &thread1_nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{nodes}, &stop, 0, std::numeric_limits<TimePoint>::max(), 334, 2};

  EXPECT_TRUE(monitor.ShouldStop(0));
  EXPECT_NE(monitor.StopReason() & kNodeLimit, 0U);
}

// 返却則の読みは、終わると node 数を戻す。戻す前の履歴が残ると、差が桁あふれして巨大な値になる。
TEST(SearchMonitorTest, NpsIgnoresNodesRolledBackAfterPrinting) {
  std::uint64_t now = 0;
  std::atomic_uint64_t nodes{0};
  NodeCounters node_counters{&nodes};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{node_counters},
                        nullptr,
                        100,
                        std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(),
                        1,
                        [&now] { return now; }};
  std::uint32_t prints = 0;
  monitor.SetPvProgress([&prints] { ++prints; });
  for (std::uint64_t i = 1; i <= NodeCounter::kHistLen; ++i) {
    now = i * 100;
    nodes = 1000 + i * 500;
    monitor.TickBlockingProgress(0);
  }
  ASSERT_EQ(prints, NodeCounter::kHistLen);

  nodes.fetch_sub(8000);
  monitor.AddRolledBack(8000);
  ASSERT_EQ(monitor.NodeCount(), 1000U);
  EXPECT_EQ(monitor.Nps(), 0U);

  now = 2100;
  nodes = 5000;
  EXPECT_EQ(monitor.Nps(), 2000U);  // 最も古い表示(100 ms)から 2 秒で、戻した後に 4000 node 進んだ
}

TEST(SearchMonitorTest, ExplicitTimeLimitStopsWhileUnlimitedTimeContinues) {
  NpmsecScope npmsec_scope;
  std::uint64_t now = 0;
  const auto clock = [&now] { return now; };
  std::atomic_uint64_t limited_nodes{0};
  std::atomic_uint64_t unlimited_nodes{0};
  NodeCounters limited_node_counters{&limited_nodes};
  NodeCounters unlimited_node_counters{&unlimited_nodes};
  std::atomic_bool limited_stop{false};
  std::atomic_bool unlimited_stop{false};
  SearchMonitor limited{Span<std::atomic_uint64_t*>{limited_node_counters},
                        &limited_stop,
                        0,
                        1,
                        std::numeric_limits<std::uint64_t>::max(),
                        1,
                        clock};
  SearchMonitor unlimited{Span<std::atomic_uint64_t*>{unlimited_node_counters},
                          &unlimited_stop,
                          0,
                          std::numeric_limits<TimePoint>::max(),
                          std::numeric_limits<std::uint64_t>::max(),
                          1,
                          clock};

  now = 110;

  EXPECT_TRUE(PollUntilStop(limited));
  EXPECT_NE(limited.StopReason() & kTimeLimit, 0U);
  EXPECT_EQ(limited.StopReason() & kNodeLimit, 0U);
  EXPECT_FALSE(PollUntilStop(unlimited));
  EXPECT_EQ(unlimited.StopReason(), kNone);
}

TEST(SearchMonitorTest, PvConstructionGraceExtendsTimeLimitWithoutExternalStop) {
  NpmsecScope npmsec_scope;
  std::uint64_t now = 0;
  const auto clock = [&now] { return now; };
  std::atomic_uint64_t nodes{0};
  NodeCounters node_counters{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{node_counters}, &stop, 0,    1,
                        std::numeric_limits<std::uint64_t>::max(),  1,     clock};

  now = 110;
  ASSERT_TRUE(PollUntilStop(monitor));
  ASSERT_NE(monitor.StopReason() & kTimeLimit, 0U);

  monitor.ExtendTimeLimit(1000);

  EXPECT_EQ(monitor.StopReason() & kTimeLimit, 0U);
  EXPECT_FALSE(monitor.ShouldStop(0));
}

TEST(SearchMonitorTest, PvConstructionGracePreservesExternalStopBeforeExtension) {
  NpmsecScope npmsec_scope;
  std::uint64_t now = 0;
  const auto clock = [&now] { return now; };
  std::atomic_uint64_t nodes{0};
  NodeCounters node_counters{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{node_counters}, &stop, 0,    1,
                        std::numeric_limits<std::uint64_t>::max(),  1,     clock};

  stop.store(true, std::memory_order_release);
  now = 110;
  ASSERT_TRUE(PollUntilStop(monitor));
  ASSERT_NE(monitor.StopReason() & kTimeLimit, 0U);
  ASSERT_NE(monitor.StopReason() & kThreadsStop, 0U);

  monitor.ExtendTimeLimit(1000);

  EXPECT_NE(monitor.StopReason() & kThreadsStop, 0U);
  EXPECT_TRUE(monitor.ShouldStop(0));
}

TEST(SearchMonitorTest, PvConstructionGraceDetectsExternalStopAfterExtension) {
  NpmsecScope npmsec_scope;
  std::uint64_t now = 0;
  const auto clock = [&now] { return now; };
  std::atomic_uint64_t nodes{0};
  NodeCounters node_counters{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{node_counters}, &stop, 0,    1,
                        std::numeric_limits<std::uint64_t>::max(),  1,     clock};

  now = 110;
  ASSERT_TRUE(PollUntilStop(monitor));
  ASSERT_NE(monitor.StopReason() & kTimeLimit, 0U);

  monitor.ExtendTimeLimit(1000);
  EXPECT_EQ(monitor.StopReason() & kTimeLimit, 0U);

  stop.store(true, std::memory_order_release);
  now = 220;
  ASSERT_TRUE(PollUntilStop(monitor));

  EXPECT_NE(monitor.StopReason() & kThreadsStop, 0U);
  EXPECT_EQ(monitor.StopReason() & kTimeLimit, 0U);
}

TEST(SearchMonitorTest, ClockIgnoredSkipsTimeLimitButHonorsExternalStopAndKeepsAllThreadCounts) {
  NpmsecScope npmsec_scope;
  std::uint64_t now = 0;
  const auto clock = [&now] { return now; };
  std::atomic_uint64_t first{5}, second{7};
  NodeCounters node_counters{&first, &second};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{node_counters}, &stop, 0,    100,
                        std::numeric_limits<std::uint64_t>::max(),  2,     clock};

  EXPECT_FALSE(monitor.SetClockIgnored(true));
  now = 100000;
  for (int i = 0; i < 1000; ++i) {
    ASSERT_FALSE(monitor.ShouldStop(0, true));
  }
  EXPECT_EQ(monitor.StopReason() & kTimeLimit, 0U);
  // 保存TT再生と違い、他threadのnodeも合計に含める。
  EXPECT_EQ(monitor.NodeCount(), 12U);

  // 解除後は時計が再び効く。
  EXPECT_TRUE(monitor.SetClockIgnored(false));
  ASSERT_TRUE(PollUntilStop(monitor));
  EXPECT_NE(monitor.StopReason() & kTimeLimit, 0U);
}

TEST(SearchMonitorTest, ClockIgnoredHonorsExternalStop) {
  NpmsecScope npmsec_scope;
  std::uint64_t now = 100000;
  const auto clock = [&now] { return now; };
  std::atomic_uint64_t nodes{0};
  NodeCounters node_counters{&nodes};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{node_counters}, &stop, 0,    100,
                        std::numeric_limits<std::uint64_t>::max(),  1,     clock};

  monitor.SetClockIgnored(true);
  EXPECT_FALSE(monitor.ShouldStop(0, true));
  stop.store(true, std::memory_order_release);
  EXPECT_TRUE(monitor.ShouldStop(0));
  EXPECT_NE(monitor.StopReason() & kThreadsStop, 0U);
  EXPECT_EQ(monitor.StopReason() & kTimeLimit, 0U);
}

TEST(SearchMonitorTest, RestartLocalQueryPreservesExternalStop) {
  std::atomic_uint64_t nodes{7};
  NodeCounters counters{&nodes};
  std::atomic_bool cancel{true};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counters},     &cancel, 0, std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(), 1};
  monitor.RestartCooperativeLocalQuery();
  EXPECT_TRUE(monitor.ShouldStop(0));
  cancel.store(false);
  monitor.RestartCooperativeLocalQuery();
  EXPECT_FALSE(monitor.ShouldStop(0));
  EXPECT_EQ(monitor.NodeCount(), 7U);
}

TEST(SearchMonitorTest, PvIntegrityStopIsDistinctFromExternalStop) {
  std::atomic_uint64_t nodes{0};
  NodeCounters counters{&nodes};
  std::atomic_bool external_stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counters},
                        &external_stop,
                        0,
                        std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(),
                        1};
  monitor.SignalPvIntegrityFailure();
  EXPECT_TRUE(monitor.ShouldStop(0));
  EXPECT_NE(monitor.StopReason() & kPvIntegrityFailure, 0U);
  EXPECT_EQ(monitor.StopReason() & kThreadsStop, 0U);
  EXPECT_FALSE(external_stop.load());
  monitor.SetReplayWorkOnly(true);
  EXPECT_TRUE(monitor.ShouldStop(0));
  EXPECT_NE(monitor.StopReason() & kPvIntegrityFailure, 0U);
}

TEST(SearchMonitorTest, ThreadCountReflectsCounterOwners) {
  std::atomic_uint64_t first{0}, second{0};
  NodeCounters counters{&first, &second};
  std::atomic_bool stop{false};
  SearchMonitor monitor{Span<std::atomic_uint64_t*>{counters},     &stop, 0, std::numeric_limits<TimePoint>::max(),
                        std::numeric_limits<std::uint64_t>::max(), 2};
  EXPECT_EQ(monitor.ThreadCount(), 2U);
}

}  // namespace komori::search
