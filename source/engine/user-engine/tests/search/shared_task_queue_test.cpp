#include "komori/search/engine/shared_task_queue.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/monitor/search_monitor.hpp"
#include "test_lib.hpp"

namespace komori::search {
namespace {
constexpr auto kTimeout = std::chrono::seconds{5};

bool WaitUntil(const std::atomic<int>& value, int expected) {
  const auto end = std::chrono::steady_clock::now() + kTimeout;
  while (value.load() < expected && std::chrono::steady_clock::now() < end) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  return value.load() >= expected;
}

// Work() に渡す Node と SearchCore を用意する。本テストのタスクはこれらを参照しない。
class SharedTaskQueueTest : public ::testing::Test {
 protected:
  SharedTaskQueue queue_;
  std::atomic_uint64_t nodes_{0};
  NodeCounters node_counters_{&nodes_};
  std::atomic_bool stop_{false};
  tt::TranspositionTable tt_{};
  RootMoves root_moves_{};
  SearchMonitor monitor_{Span<std::atomic_uint64_t*>{node_counters_},
                         &stop_,
                         /*tt_capacity=*/1,
                         /*pv_interval_ms=*/1000,
                         /*time_limit_ms=*/std::numeric_limits<TimePoint>::max(),
                         std::numeric_limits<std::uint64_t>::max(),
                         /*num_threads=*/1};
  SearchCore core_{monitor_, tt_, root_moves_, 0, false, false, 1, false};
  ::TestNode n_{"8k/8p/7G+P/7r1/9/9/9/9/9 b Gr2b2g4s4n4l16p 1", NodeType::kOrNode};
};
}  // namespace

TEST_F(SharedTaskQueueTest, AddTaskAfterStopIsRejected) {
  EXPECT_TRUE(queue_.AddTask([](Node&, SearchCore&) {}));
  queue_.Stop();
  EXPECT_FALSE(queue_.AddTask([](Node&, SearchCore&) {}));
}

TEST_F(SharedTaskQueueTest, ResetReopensQueueAndDropsPendingTasks) {
  ASSERT_TRUE(queue_.AddTask([](Node&, SearchCore&) {}));
  queue_.Stop();
  queue_.Reset();
  EXPECT_TRUE(queue_.AddTask([](Node&, SearchCore&) {}));
}

TEST_F(SharedTaskQueueTest, WorkersExecuteEveryTaskExactlyOnce) {
  std::atomic<int> executed{0};
  constexpr int kNumTasks = 64;
  constexpr int kNumWorkers = 4;
  std::vector<std::thread> workers;
  for (int i = 0; i < kNumWorkers; ++i) {
    workers.emplace_back([&] { queue_.Work(*n_, core_); });
  }
  for (int i = 0; i < kNumTasks; ++i) {
    ASSERT_TRUE(queue_.AddTask([&](Node&, SearchCore&) { executed.fetch_add(1); }));
  }
  EXPECT_TRUE(WaitUntil(executed, kNumTasks));
  queue_.Stop();
  for (auto& w : workers) {
    w.join();
  }
  EXPECT_EQ(executed.load(), kNumTasks);
}

TEST_F(SharedTaskQueueTest, StopWakesIdleWorkers) {
  std::atomic<int> returned{0};
  std::vector<std::thread> workers;
  for (int i = 0; i < 3; ++i) {
    workers.emplace_back([&] {
      queue_.Work(*n_, core_);
      returned.fetch_add(1);
    });
  }
  std::this_thread::sleep_for(std::chrono::milliseconds{20});
  EXPECT_EQ(returned.load(), 0);
  queue_.Stop();
  EXPECT_TRUE(WaitUntil(returned, 3));
  for (auto& w : workers) {
    w.join();
  }
}

TEST_F(SharedTaskQueueTest, WorkReturnsImmediatelyAfterStop) {
  queue_.Stop();
  std::atomic<int> returned{0};
  std::thread worker([&] {
    queue_.Work(*n_, core_);
    returned.fetch_add(1);
  });
  EXPECT_TRUE(WaitUntil(returned, 1));
  worker.join();
}

// Stop() 前に積まれて未実行のタスクは、Stop() 後の Work() では実行されない（停止が優先）。
TEST_F(SharedTaskQueueTest, StopTakesPriorityOverPendingTasks) {
  std::atomic<int> executed{0};
  ASSERT_TRUE(queue_.AddTask([&](Node&, SearchCore&) { executed.fetch_add(1); }));
  queue_.Stop();
  std::atomic<int> returned{0};
  std::thread worker([&] {
    queue_.Work(*n_, core_);
    returned.fetch_add(1);
  });
  EXPECT_TRUE(WaitUntil(returned, 1));
  worker.join();
  EXPECT_EQ(executed.load(), 0);
}
}  // namespace komori::search
