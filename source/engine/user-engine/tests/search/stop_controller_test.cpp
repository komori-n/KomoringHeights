#include "komori/search/monitor/stop_controller.hpp"

#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>

#include <gtest/gtest.h>

#include "komori/search/engine/komoring_heights.hpp"
#include "komori/search/monitor/concurrent_phase.hpp"
#include "komori/search/monitor/node_counter.hpp"
#include "komori/search/monitor/search_monitor_defs.hpp"

namespace komori::search {
namespace {
constexpr std::uint64_t kNoNodeLimit = std::numeric_limits<std::uint64_t>::max();
// PeriodicAlarm は 2048 回の呼び出しごとにしか時計を確認しない。
constexpr std::uint32_t kAlarmPolls = 4096;

class StopControllerTest : public ::testing::Test {
 protected:
  void Make(TimePoint time_limit_ms, std::uint64_t node_limit, std::uint32_t num_threads) {
    controller_.emplace(counter_, &stop_, time_limit_ms, node_limit, num_threads, [this] { return now_; });
    controller_->Start();
  }

  bool PollUntilStop(std::uint32_t thread_id) {
    for (std::uint32_t i = 0; i < kAlarmPolls; ++i) {
      if (controller_->ShouldStop(thread_id)) {
        return true;
      }
    }
    return false;
  }

  std::uint64_t now_{1000};
  std::atomic_uint64_t nodes_{0};
  NodeCounters node_counters_{&nodes_};
  NodeCounter counter_{Span<std::atomic_uint64_t*>{node_counters_}};
  std::atomic_bool stop_{false};
  std::optional<StopController> controller_{};
};
}  // namespace

TEST_F(StopControllerTest, ContinuesWithoutAnyLimitReached) {
  Make(100, kNoNodeLimit, 1);
  EXPECT_FALSE(controller_->ShouldStop(0, true));
  EXPECT_EQ(controller_->StopReason(), kNone);
  EXPECT_FALSE(controller_->HasNodeLimit());
}

TEST_F(StopControllerTest, ExternalStopFlagIsReported) {
  Make(100, kNoNodeLimit, 1);
  stop_.store(true);
  EXPECT_TRUE(controller_->ShouldStop(0, true));
  EXPECT_EQ(controller_->StopReason(), kThreadsStop);
}

TEST_F(StopControllerTest, ExternalStopRequestIsVisibleWithoutPolling) {
  Make(100, kNoNodeLimit, 1);
  EXPECT_FALSE(controller_->IsExternalStopRequested());
  EXPECT_EQ(controller_->StopReason(), kNone);
  // ShouldStop() の間引きを待たず、外部stopの到着をその場で理由ビットへ反映する。
  stop_.store(true);
  EXPECT_TRUE(controller_->IsExternalStopRequested());
  EXPECT_EQ(controller_->StopReason(), kThreadsStop);
}

TEST_F(StopControllerTest, TimeLimitDoesNotCountAsExternalStopRequest) {
  Make(100, kNoNodeLimit, 1);
  now_ += 100;
  ASSERT_TRUE(controller_->ShouldStop(0, true));
  EXPECT_FALSE(controller_->IsExternalStopRequested());
}

// 時計を読まずに分かる停止要求だけを真にする。間引き周期を待たずに外部stopへ応答するための判定。
TEST_F(StopControllerTest, IsStopRequestedCheapIgnoresClockAndReportsExternalStop) {
  Make(100, kNoNodeLimit, 1);
  EXPECT_FALSE(controller_->IsStopRequestedCheap());
  now_ += 1000;
  EXPECT_FALSE(controller_->IsStopRequestedCheap());
  stop_.store(true);
  EXPECT_TRUE(controller_->IsStopRequestedCheap());
}

TEST_F(StopControllerTest, IsStopRequestedCheapReportsStopReasonAndNodeLimit) {
  Make(1000, 10, 1);
  EXPECT_FALSE(controller_->IsStopRequestedCheap());
  nodes_.store(9);
  EXPECT_FALSE(controller_->IsStopRequestedCheap());
  // 集計の間引き周期を待たず、node上限への到達をその場で返す。
  nodes_.store(10);
  EXPECT_TRUE(controller_->IsStopRequestedCheap());

  Make(1000, kNoNodeLimit, 1);
  EXPECT_FALSE(controller_->IsStopRequestedCheap());
  controller_->SignalSolutionFound();
  EXPECT_TRUE(controller_->IsStopRequestedCheap());
  controller_->ResetSolutionFound();
  EXPECT_FALSE(controller_->IsStopRequestedCheap());
}

TEST_F(StopControllerTest, TimeLimitIsReportedAtLimit) {
  Make(100, kNoNodeLimit, 1);
  now_ += 99;
  EXPECT_FALSE(controller_->ShouldStop(0, true));
  EXPECT_EQ(controller_->RemainingMs(0), 1);
  now_ += 1;
  EXPECT_TRUE(controller_->ShouldStop(0, true));
  EXPECT_EQ(controller_->StopReason(), kTimeLimit);
  EXPECT_EQ(controller_->RemainingMs(0), 0);
}

TEST_F(StopControllerTest, NodeLimitIsReportedAtLimit) {
  Make(1000, 10, 1);
  EXPECT_TRUE(controller_->HasNodeLimit());
  nodes_.store(9);
  EXPECT_FALSE(controller_->ShouldStop(0, true));
  nodes_.store(10);
  // 集計は4096回に1回のため、制限到達後も最大4095回は検出されない（最大超過量の上限）。
  EXPECT_TRUE(PollUntilStop(0));
  EXPECT_EQ(controller_->StopReason(), kNodeLimit);
}

TEST_F(StopControllerTest, NodeLimitIsCheckedOncePerIntervalPerThread) {
  Make(1000, 1 << 20, 2);
  ASSERT_FALSE(controller_->ShouldStop(0));  // 初回は必ず集計する
  nodes_.store(1 << 20);
  std::uint32_t calls = 0;
  while (!controller_->ShouldStop(0)) {
    ++calls;
    ASSERT_LT(calls, kAlarmPolls);
  }
  EXPECT_EQ(calls, kAlarmPolls - 1);  // 超過検出までの呼び出しは周期未満
  EXPECT_EQ(controller_->StopReason(), kNodeLimit);
  // 他スレッドも停止理由を共有する。
  EXPECT_TRUE(controller_->ShouldStop(1));
}

TEST_F(StopControllerTest, SmallNodeLimitIsCheckedOnEveryCall) {
  Make(1000, 1, 1);
  ASSERT_FALSE(controller_->ShouldStop(0));
  nodes_.store(1);
  EXPECT_TRUE(controller_->ShouldStop(0));
}

TEST_F(StopControllerTest, SolutionFoundFlagCanBeSetAndReset) {
  Make(1000, kNoNodeLimit, 1);
  controller_->SignalSolutionFound();
  EXPECT_TRUE(controller_->ShouldStop(0));
  EXPECT_EQ(controller_->StopReason(), kSolutionFound);
  controller_->ResetSolutionFound();
  EXPECT_EQ(controller_->StopReason(), kNone);
  EXPECT_FALSE(controller_->ShouldStop(0, true));
}

TEST_F(StopControllerTest, ResetSolutionFoundKeepsOtherReasons) {
  Make(1000, kNoNodeLimit, 1);
  stop_.store(true);
  ASSERT_TRUE(controller_->ShouldStop(0, true));
  controller_->SignalSolutionFound();
  controller_->ResetSolutionFound();
  EXPECT_EQ(controller_->StopReason(), kThreadsStop);
}

TEST_F(StopControllerTest, PvIntegrityFailureIsKeptSeparateFromExternalStop) {
  Make(1000, kNoNodeLimit, 1);
  controller_->SignalPvIntegrityFailure();
  EXPECT_TRUE(controller_->ShouldStop(0));
  EXPECT_EQ(controller_->StopReason(), kPvIntegrityFailure);
}

TEST_F(StopControllerTest, StartClearsPreviousStopReason) {
  Make(1000, kNoNodeLimit, 1);
  controller_->SignalPvIntegrityFailure();
  controller_->Start();
  EXPECT_EQ(controller_->StopReason(), kNone);
  EXPECT_FALSE(controller_->ShouldStop(0, true));
}

TEST_F(StopControllerTest, ExtendTimeLimitClearsTimeLimitAndMovesDeadlineForAllThreads) {
  Make(100, kNoNodeLimit, 3);
  now_ += 100;
  ASSERT_TRUE(controller_->ShouldStop(0, true));
  ASSERT_EQ(controller_->StopReason(), kTimeLimit);

  controller_->ExtendTimeLimit(50);
  EXPECT_EQ(controller_->StopReason(), kNone);
  for (std::uint32_t i = 0; i < 3; ++i) {
    EXPECT_EQ(controller_->RemainingMs(i), 50);
    EXPECT_FALSE(controller_->ShouldStop(i, true));
  }
  now_ += 50;
  EXPECT_TRUE(controller_->ShouldStop(2, true));
  EXPECT_EQ(controller_->StopReason(), kTimeLimit);
}

TEST_F(StopControllerTest, ExtendTimeLimitNeverShortensLimit) {
  Make(1000, kNoNodeLimit, 1);
  now_ += 10;
  controller_->ExtendTimeLimit(5);
  EXPECT_EQ(controller_->RemainingMs(0), 990);
}

// 並行区間（DispatchAll の enqueue から合流まで）を出た後は ExtendTimeLimit を呼べる。NDEBUG でも通る。
TEST_F(StopControllerTest, ExtendTimeLimitAfterConcurrentPhaseScopeIsAccepted) {
  Make(100, kNoNodeLimit, 2);
  {
    const ConcurrentPhase::Scope scope{&controller_->GetConcurrentPhase()};
  }
  EXPECT_FALSE(controller_->GetConcurrentPhase().IsActive());
  controller_->GetConcurrentPhase().AssertQuiescent();
  controller_->ExtendTimeLimit(50);
  EXPECT_EQ(controller_->RemainingMs(0), 100);
}

// phase を設定しない（nullptr）Scope は何もしない。単体利用の SearchCoordinator が使う。
TEST_F(StopControllerTest, NullConcurrentPhaseScopeDoesNothing) {
  Make(100, kNoNodeLimit, 1);
  const ConcurrentPhase::Scope scope{nullptr};
  controller_->ExtendTimeLimit(50);
  EXPECT_EQ(controller_->RemainingMs(0), 100);
}

#ifndef NDEBUG
TEST_F(StopControllerTest, ConcurrentPhaseIsActiveWhileAnyScopeIsAlive) {
  Make(100, kNoNodeLimit, 1);
  auto& phase = controller_->GetConcurrentPhase();
  EXPECT_FALSE(phase.IsActive());
  {
    const ConcurrentPhase::Scope outer{&phase};
    EXPECT_TRUE(phase.IsActive());
    {
      const ConcurrentPhase::Scope inner{&phase};
      EXPECT_TRUE(phase.IsActive());
    }
    EXPECT_TRUE(phase.IsActive());
  }
  EXPECT_FALSE(phase.IsActive());
}

// 区間内（sub thread が ShouldStop() を呼びうる間）の ExtendTimeLimit は debug assert で落ちる。
TEST_F(StopControllerTest, ExtendTimeLimitInsideConcurrentPhaseDies) {
  Make(100, kNoNodeLimit, 2);
  const ConcurrentPhase::Scope scope{&controller_->GetConcurrentPhase()};
  EXPECT_DEATH_IF_SUPPORTED(controller_->ExtendTimeLimit(50), "must not be called while sub threads");
}
#endif

TEST_F(StopControllerTest, ExtendTimeLimitKeepsOtherReasons) {
  Make(100, kNoNodeLimit, 1);
  stop_.store(true);
  now_ += 100;
  ASSERT_TRUE(controller_->ShouldStop(0, true));
  ASSERT_EQ(controller_->StopReason(), kThreadsStop | kTimeLimit);
  controller_->ExtendTimeLimit(50);
  EXPECT_EQ(controller_->StopReason(), kThreadsStop);
}

TEST_F(StopControllerTest, ThreadAlarmsAreIndependentAndStopReasonIsShared) {
  Make(100, kNoNodeLimit, 2);
  now_ += 100;
  // thread 1 は自分の alarm が周期に達するまで時間切れを検出しない。
  for (std::uint32_t i = 0; i < 100; ++i) {
    EXPECT_FALSE(controller_->ShouldStop(1));
  }
  EXPECT_EQ(controller_->StopReason(), kNone);

  // thread 0 の検出は共有の停止理由を通じて thread 1 に伝わる。
  EXPECT_TRUE(controller_->ShouldStop(0, true));
  EXPECT_TRUE(controller_->ShouldStop(1));
}

TEST_F(StopControllerTest, EachThreadAlarmEventuallyDetectsTimeLimit) {
  Make(100, kNoNodeLimit, 2);
  now_ += 100;
  EXPECT_TRUE(PollUntilStop(1));
  EXPECT_EQ(controller_->StopReason(), kTimeLimit);
}

TEST_F(StopControllerTest, ReplayWorkOnlyIgnoresTimeLimitButHonorsNodeLimitAndStop) {
  Make(100, 10, 1);
  now_ += 100;
  ASSERT_TRUE(controller_->ShouldStop(0, true));
  ASSERT_EQ(controller_->StopReason(), kTimeLimit);

  EXPECT_FALSE(controller_->SetReplayWorkOnly(true));
  EXPECT_EQ(controller_->StopReason(), kNone);
  now_ += 1000;
  EXPECT_FALSE(controller_->ShouldStop(0, true));

  nodes_.store(10);
  EXPECT_TRUE(PollUntilStop(0));
  EXPECT_EQ(controller_->StopReason(), kNodeLimit);

  controller_->Start();
  nodes_.store(0);
  stop_.store(true);
  EXPECT_FALSE(controller_->SetReplayWorkOnly(true));
  EXPECT_TRUE(controller_->ShouldStop(0));
  EXPECT_NE(controller_->StopReason() & kThreadsStop, 0U);
}

TEST_F(StopControllerTest, SetReplayWorkOnlyReturnsPreviousValueAndStartResetsIt) {
  Make(100, kNoNodeLimit, 1);
  EXPECT_FALSE(controller_->SetReplayWorkOnly(true));
  EXPECT_TRUE(controller_->SetReplayWorkOnly(false));
  EXPECT_FALSE(controller_->SetReplayWorkOnly(true));
  controller_->Start();
  now_ += 100;
  EXPECT_TRUE(controller_->ShouldStop(0, true));
  EXPECT_EQ(controller_->StopReason(), kTimeLimit);
}
}  // namespace komori::search

namespace komori::search {
TEST_F(StopControllerTest, PvDeadlineStopsWhileClockIsIgnoredWithoutWaitingForAlarm) {
  Make(100000, kNoNodeLimit, 1);
  controller_->SetReplayWorkOnly(true);
  controller_->SetPvDeadline(5000);
  // 注入した時計で期限の手前なら、何回呼んでも止まらない。
  EXPECT_FALSE(PollUntilStop(0));
  now_ += 4999;
  EXPECT_FALSE(PollUntilStop(0));
  now_ += 1;
  // 時計の間引き周期(2048 回)より少ない呼出しで検知する。
  bool stopped = false;
  for (int i = 0; i < 64 && !stopped; ++i) {
    stopped = controller_->ShouldStop(0);
  }
  EXPECT_TRUE(stopped);
  EXPECT_EQ(controller_->StopReason(), kTimeLimit);
}

TEST_F(StopControllerTest, PvDeadlineIsClearedByStartAndAbsentByDefault) {
  Make(100000, kNoNodeLimit, 1);
  controller_->SetReplayWorkOnly(true);
  now_ += 1000000;
  EXPECT_FALSE(PollUntilStop(0));
  controller_->SetPvDeadline(0);
  controller_->Start();
  controller_->SetReplayWorkOnly(true);
  EXPECT_FALSE(PollUntilStop(0));
}
}  // namespace komori::search

namespace komori::search {
TEST(PvDeadlineTest, KeepsMarginBeforeGoMateLimit) {
  Search::LimitsType limits;
  EXPECT_EQ(detail::CalcPvDeadline(limits), std::numeric_limits<TimePoint>::max());
  limits.mate = 60000;
  EXPECT_EQ(detail::CalcPvDeadline(limits), 57000);
  limits.mate = 10000;
  EXPECT_EQ(detail::CalcPvDeadline(limits), 8000);
  limits.mate = 1000;
  EXPECT_EQ(detail::CalcPvDeadline(limits), 500);
}
}  // namespace komori::search
