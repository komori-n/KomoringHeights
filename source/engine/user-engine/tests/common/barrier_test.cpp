#include "komori/common/barrier.hpp"

#include <atomic>
#include <thread>

#include <gtest/gtest.h>

#include "test_lib.hpp"

namespace komori {
TEST(Barrier, Await) {
  Barrier barrier{2};
  std::atomic<int> counter = 0;
  const auto result = ParallelExecute(
      std::chrono::milliseconds{100},
      [&]() {
        barrier.Await();
        counter++;
      },
      [&]() {
        barrier.Await();
        counter++;
      });
  EXPECT_TRUE(result);
  EXPECT_EQ(counter, 2);
}

TEST(Barrier, Touch) {
  Barrier barrier{2};
  std::atomic<int> counter = 0;
  const auto result = ParallelExecute(
      std::chrono::milliseconds{100},
      [&]() {
        barrier.Touch();
        counter++;
      },
      [&]() {
        barrier.Await();
        counter++;
      });
  EXPECT_TRUE(result);
  EXPECT_EQ(counter, 2);
}

TEST(Barrier, AwaitPollingCallsPollWhileWaiting) {
  Barrier barrier{2};
  std::atomic<int> polls = 0;
  const auto result = ParallelExecute(
      std::chrono::milliseconds{1000}, [&]() { barrier.AwaitPolling(std::chrono::milliseconds{1}, [&] { polls++; }); },
      [&]() {
        while (polls == 0) {
          std::this_thread::yield();
        }
        barrier.Touch();
      });
  EXPECT_TRUE(result);
  EXPECT_GT(polls, 0);
}
}  // namespace komori
