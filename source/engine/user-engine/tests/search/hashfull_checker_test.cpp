#include "komori/search/monitor/hashfull_checker.hpp"

#include <atomic>

#include <gtest/gtest.h>

#include "komori/search/monitor/node_counter.hpp"
#include "komori/search/monitor/search_monitor_defs.hpp"

namespace komori::search {

TEST(HashfullCheckerTest, ShouldCheckReturnsTrueAfterInterval) {
  std::atomic_uint64_t nodes{0};
  NodeCounters node_counters{&nodes};
  NodeCounter counter{Span<std::atomic_uint64_t*>{node_counters}};
  HashfullChecker checker{counter, 200};
  checker.ResetNext();
  const auto skip_ratio = detail::HashfullCheckSkipRatio(200);

  nodes.store(9, std::memory_order_relaxed);
  for (std::uint32_t i = 0; i < skip_ratio; ++i) {
    EXPECT_FALSE(checker.ShouldCheck());
  }
  nodes.store(10, std::memory_order_relaxed);
  for (std::uint32_t i = 1; i < skip_ratio; ++i) {
    EXPECT_FALSE(checker.ShouldCheck());
  }
  EXPECT_TRUE(checker.ShouldCheck());
  EXPECT_FALSE(checker.ShouldCheck());
}

TEST(HashfullCheckerTest, ResetNextUpdatesNextCheck) {
  std::atomic_uint64_t nodes{0};
  NodeCounters node_counters{&nodes};
  NodeCounter counter{Span<std::atomic_uint64_t*>{node_counters}};
  HashfullChecker checker{counter, 200};
  checker.ResetNext();
  const auto skip_ratio = detail::HashfullCheckSkipRatio(200);

  nodes.store(10, std::memory_order_relaxed);
  for (std::uint32_t i = 0; i < skip_ratio; ++i) {
    checker.ShouldCheck();
  }

  nodes.store(20, std::memory_order_relaxed);
  checker.ResetNext();
  nodes.store(29, std::memory_order_relaxed);
  for (std::uint32_t i = 0; i < skip_ratio; ++i) {
    EXPECT_FALSE(checker.ShouldCheck());
  }
  nodes.store(30, std::memory_order_relaxed);
  for (std::uint32_t i = 1; i < skip_ratio; ++i) {
    EXPECT_FALSE(checker.ShouldCheck());
  }
  EXPECT_TRUE(checker.ShouldCheck());
}

TEST(HashfullCheckerTest, RewindNextFollowsRolledBackNodes) {
  std::atomic_uint64_t nodes{0};
  NodeCounters node_counters{&nodes};
  NodeCounter counter{Span<std::atomic_uint64_t*>{node_counters}};
  HashfullChecker checker{counter, 200};
  const auto skip_ratio = detail::HashfullCheckSkipRatio(200);

  // 1000 node 進めた所で次の確認を決め、その 1000 node を数え直しで戻す。
  nodes.store(1000, std::memory_order_relaxed);
  checker.ResetNext();
  nodes.store(0, std::memory_order_relaxed);
  checker.RewindNext(1000);

  nodes.store(10, std::memory_order_relaxed);
  for (std::uint32_t i = 1; i < skip_ratio; ++i) {
    EXPECT_FALSE(checker.ShouldCheck());
  }
  EXPECT_TRUE(checker.ShouldCheck());
}

TEST(HashfullCheckerTest, RewindNextStopsAtZero) {
  std::atomic_uint64_t nodes{0};
  NodeCounters node_counters{&nodes};
  NodeCounter counter{Span<std::atomic_uint64_t*>{node_counters}};
  HashfullChecker checker{counter, 200};
  const auto skip_ratio = detail::HashfullCheckSkipRatio(200);

  checker.ResetNext();
  checker.RewindNext(1000);
  for (std::uint32_t i = 1; i < skip_ratio; ++i) {
    EXPECT_FALSE(checker.ShouldCheck());
  }
  EXPECT_TRUE(checker.ShouldCheck());
}

TEST(HashfullCheckerTest, HashfullCheckIntervalIsFivePercentOfCapacity) {
  EXPECT_EQ(detail::HashfullCheckInterval(0), 0U);
  EXPECT_EQ(detail::HashfullCheckInterval(19), 0U);
  EXPECT_EQ(detail::HashfullCheckInterval(20), 1U);
  EXPECT_EQ(detail::HashfullCheckInterval(200), 10U);
  EXPECT_EQ(detail::HashfullCheckInterval(219), 10U);
}

TEST(HashfullCheckerTest, HashfullCheckSkipRatioScalesByCapacity) {
  EXPECT_EQ(detail::HashfullCheckSkipRatio(10), detail::kMinHashfullCheckSkipRatio);
  EXPECT_EQ(detail::HashfullCheckSkipRatio(1024 * detail::kHashfullCheckSkipCapacityDivisor), 1024);
  EXPECT_EQ(detail::HashfullCheckSkipRatio(1000000), detail::kMaxHashfullCheckSkipRatio);
}

}  // namespace komori::search
