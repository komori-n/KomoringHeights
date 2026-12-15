#include "komori/common/periodic_alarm.hpp"

#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

namespace komori {
namespace {
bool PollUntilNotify(PeriodicAlarm& alarm) {
  constexpr std::uint32_t kMaxPolls = 4096;
  for (std::uint32_t i = 0; i < kMaxPolls; ++i) {
    if (alarm.Tick()) {
      return true;
    }
  }
  return false;
}
}  // namespace

TEST(PeriodicAlarm, Tick) {
  std::uint64_t now = 0;
  PeriodicAlarm alarm{[&now] { return now; }};

  alarm.Start(100);
  EXPECT_FALSE(PollUntilNotify(alarm));

  now = 99;
  EXPECT_FALSE(PollUntilNotify(alarm));
  now = 100;
  EXPECT_TRUE(PollUntilNotify(alarm));
  now = 199;
  EXPECT_FALSE(PollUntilNotify(alarm));
  now = 200;
  EXPECT_TRUE(PollUntilNotify(alarm));
}

TEST(PeriodicAlarm, Infinite) {
  std::uint64_t now = 0;
  PeriodicAlarm alarm{[&now] { return now; }};

  alarm.Start(std::numeric_limits<std::uint64_t>::max());
  now = std::numeric_limits<std::uint64_t>::max() - 1;
  EXPECT_FALSE(PollUntilNotify(alarm));
}

TEST(PeriodicAlarm, StopAndRestart) {
  std::uint64_t now = 0;
  PeriodicAlarm alarm{[&now] { return now; }};

  alarm.Start(100);
  alarm.Stop();
  now = 100;

  alarm.Start(50);
  now = 149;
  EXPECT_FALSE(PollUntilNotify(alarm));
  now = 150;
  EXPECT_TRUE(PollUntilNotify(alarm));
}

TEST(PeriodicAlarm, PollChecksClockOnEveryCall) {
  std::uint64_t now = 0;
  PeriodicAlarm alarm{[&now] { return now; }};

  alarm.Start(100);
  now = 99;
  EXPECT_FALSE(alarm.Poll());
  now = 100;
  EXPECT_TRUE(alarm.Poll());
  EXPECT_FALSE(alarm.Poll());
}

#ifndef NDEBUG
TEST(PeriodicAlarm, TickBeforeStartDies) {
  PeriodicAlarm alarm{[] { return std::uint64_t{0}; }};
  EXPECT_DEATH_IF_SUPPORTED(alarm.Tick(), "check_skip_remain_");
}

TEST(PeriodicAlarm, TickAfterStopDies) {
  PeriodicAlarm alarm{[] { return std::uint64_t{0}; }};
  alarm.Start(100);
  alarm.Stop();
  EXPECT_DEATH_IF_SUPPORTED(alarm.Tick(), "check_skip_remain_");
}
#endif
}  // namespace komori
