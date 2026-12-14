#include "komori/search/monitor/print_scheduler.hpp"

#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

namespace komori::search {
namespace {
bool PollUntilPrint(PrintScheduler& scheduler) {
  constexpr std::uint32_t kMaxPolls = 4096;
  for (std::uint32_t i = 0; i < kMaxPolls; ++i) {
    if (scheduler.ShouldPrint()) {
      return true;
    }
  }
  return false;
}
}  // namespace

TEST(PrintSchedulerTest, ShouldPrintAfterInterval) {
  std::uint64_t now = 0;
  PrintScheduler scheduler{50, [&now] { return now; }};

  EXPECT_FALSE(PollUntilPrint(scheduler));
  now = 49;
  EXPECT_FALSE(PollUntilPrint(scheduler));
  now = 50;
  EXPECT_TRUE(PollUntilPrint(scheduler));
}

TEST(PrintSchedulerTest, ShouldPrintNotTriggeredForLargeInterval) {
  std::uint64_t now = 0;
  PrintScheduler scheduler{std::numeric_limits<std::uint64_t>::max(), [&now] { return now; }};

  now = std::numeric_limits<std::uint64_t>::max() - 1;
  EXPECT_FALSE(PollUntilPrint(scheduler));
}

TEST(PrintSchedulerTest, ZeroIntervalDisablesPrinting) {
  std::uint64_t now = 0;
  PrintScheduler scheduler{0, [&now] { return now; }};

  now = std::numeric_limits<std::uint64_t>::max();
  EXPECT_FALSE(PollUntilPrint(scheduler));
}

}  // namespace komori::search
