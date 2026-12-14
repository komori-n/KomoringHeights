#include <atomic>
#include <cstdint>
#include <limits>
#include <memory>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
constexpr std::uint64_t kInterval = 16;
constexpr TimePoint kTimeLimitMs = 1000;
constexpr std::uint64_t kMaxCalls = std::uint64_t{1} << 20;

// 時計を差し替えられる monitor を持つ、PV scope 外（`ShouldStop()` が完全判定の経路）の SearchCore。
class StopBatchRig {
 public:
  explicit StopBatchRig(std::uint64_t node_limit)
      : monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                 &stop_,
                 /*tt_capacity=*/1,
                 /*pv_interval_ms=*/1000,
                 kTimeLimitMs,
                 node_limit,
                 /*num_threads=*/1,
                 [this] { return now_; }},
        core_{monitor_, tt_, root_moves_, 0, false, false, 1, false} {
    tt_.Resize(1);
  }

  SearchCore& Core() { return core_; }
  void AdvanceClock(std::uint64_t ms) { now_ += ms; }
  void RaiseStop() { stop_.store(true); }
  void AddNodes(std::uint64_t count) { nodes_.fetch_add(count); }
  SearchMonitor& Monitor() { return monitor_; }

 private:
  std::uint64_t now_{0};
  std::atomic_uint64_t& nodes_{ResetSearchNodes()};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_;
  SearchCore core_;
};

// SearchCore は大きいためスタックではなくヒープに置く。
std::unique_ptr<StopBatchRig> MakeRig(std::uint64_t node_limit = std::numeric_limits<std::uint64_t>::max()) {
  return std::make_unique<StopBatchRig>(node_limit);
}

// 時計だけが停止を知らせる状態で、`ShouldStop()` を逐次に呼んで初めて真になる呼出し回数（1始まり）。
std::uint64_t SequentialCallsUntilTimeStop() {
  const auto rig_ptr = MakeRig();
  auto& rig = *rig_ptr;
  rig.AdvanceClock(kTimeLimitMs);
  for (std::uint64_t calls = 1; calls <= kMaxCalls; ++calls) {
    if (rig.Core().ShouldStop()) {
      return calls;
    }
  }
  return 0;
}
}  // namespace

// 一括判定は、逐次に呼んだ場合に偽が続く間だけ真を返す。時計による停止は共有monitorの間引きにしたがって
// 検出されるので、k回ずつまとめても、逐次判定が初めて真になる呼出し回数の手前で止まる。
TEST(SearchCoreStopBatchTest, BatchStopsAtTheSameCallCountAsSequentialShouldStop) {
  const std::uint64_t sequential_stop = SequentialCallsUntilTimeStop();
  ASSERT_GT(sequential_stop, 0U);
  // 共有monitorは `kInterval` 回に1回だけ判定される。
  ASSERT_EQ(sequential_stop % kInterval, 0U);

  // 一括の幅が間引き周期より大きいと、1回の判定で複数周期をまたぐため、逐次より検出が遅れる。
  for (const std::uint64_t batch : {1U, 7U, 16U}) {
    const auto rig_ptr = MakeRig();
    auto& rig = *rig_ptr;
    rig.AdvanceClock(kTimeLimitMs);
    std::uint64_t done = 0;
    while (rig.Core().TryShouldNotStopBatch(batch)) {
      done += batch;
      ASSERT_LT(done, kMaxCalls) << "batch=" << batch;
    }
    // 失敗した一括の範囲 (done, done + batch] に、逐次判定が初めて真になる回が含まれる。
    EXPECT_LT(done, sequential_stop) << "batch=" << batch;
    EXPECT_GE(done + batch, sequential_stop) << "batch=" << batch;
  }
}

// 外部stopなど時計を読まずに分かる停止要求があれば、間引き周期を待たず毎回共有monitorを判定する。
// 時計だけが停止を知らせる場合は周期ごとにしか判定しないため、検出は周期の分だけ遅い。
TEST(SearchCoreStopBatchTest, CheapStopRequestChecksSharedMonitorOnEveryCall) {
  const std::uint64_t clock_only_stop = SequentialCallsUntilTimeStop();
  ASSERT_GT(clock_only_stop, 0U);

  const auto sequential_ptr = MakeRig();
  ASSERT_FALSE(sequential_ptr->Core().ShouldStop());
  sequential_ptr->RaiseStop();
  // 時計の確認は通知周期（100ms）が過ぎるまで外部stopを読まない。時間切れにはしない範囲で進める。
  sequential_ptr->AdvanceClock(200);
  std::uint64_t sequential_calls = 1;
  while (!sequential_ptr->Core().ShouldStop()) {
    ++sequential_calls;
    ASSERT_LT(sequential_calls, kMaxCalls);
  }
  EXPECT_LT(sequential_calls, clock_only_stop);

  const auto batch_ptr = MakeRig();
  ASSERT_TRUE(batch_ptr->Core().TryShouldNotStopBatch(1));
  batch_ptr->RaiseStop();
  batch_ptr->AdvanceClock(200);
  std::uint64_t batch_calls = 1;
  while (batch_ptr->Core().TryShouldNotStopBatch(1)) {
    ++batch_calls;
    ASSERT_LT(batch_calls, kMaxCalls);
  }
  EXPECT_LT(batch_calls, clock_only_stop);
  EXPECT_TRUE(batch_ptr->Core().ShouldStop());
}

TEST(SearchCoreStopBatchTest, NodeLimitRejectsBatchWithoutCrossingInterval) {
  const auto rig_ptr = MakeRig(/*node_limit=*/100);
  auto& rig = *rig_ptr;
  ASSERT_TRUE(rig.Core().TryShouldNotStopBatch(1));
  rig.AddNodes(100);
  EXPECT_FALSE(rig.Core().TryShouldNotStopBatch(1));
}

// 局所の停止（PV作業枠）は、一括の判定にも効く。
TEST(SearchCoreStopBatchTest, PvWorkBudgetExhaustionRejectsBatch) {
  const auto rig_ptr = MakeRig();
  auto& rig = *rig_ptr;
  PvWorkBudget::Scope work{0, "pv_nodes=10"};
  ASSERT_TRUE(rig.Core().TryShouldNotStopBatch(100));
  rig.AddNodes(10);
  EXPECT_FALSE(rig.Core().TryShouldNotStopBatch(1));
  EXPECT_TRUE(rig.Core().ShouldStop());
}

TEST(SearchCoreStopBatchTest, ZeroCountBatchAlwaysSucceedsWhenNothingStops) {
  const auto rig_ptr = MakeRig();
  auto& rig = *rig_ptr;
  EXPECT_TRUE(rig.Core().TryShouldNotStopBatch(0));
}
}  // namespace komori::search
