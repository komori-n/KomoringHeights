#include "komori/search/construct/port/narrow_defense_failure_log.hpp"

#include <gtest/gtest.h>

namespace komori::search {
namespace {
constexpr Key kBoard{0x1234};
constexpr Key kPath{0x5678};
constexpr int kGoal = 39;
constexpr std::uint64_t kLimit = 200000;
}  // namespace

TEST(NarrowDefenseFailureLogTest, EmptyLogCoversNothing) {
  const NarrowDefenseFailureLog log;
  EXPECT_FALSE(log.Covers(kBoard, kPath, kGoal, kLimit));
  EXPECT_EQ(log.Size(), 0U);
}

TEST(NarrowDefenseFailureLogTest, InterruptedCheckIsNotRepeatedWithSameOrSmallerLimit) {
  NarrowDefenseFailureLog log;
  log.Record(kBoard, kPath, kGoal, kLimit);
  EXPECT_TRUE(log.Covers(kBoard, kPath, kGoal, kLimit));
  // セッション残りが少ないときの小さい上限でも、同じ範囲の読み直しになるので省く。
  EXPECT_TRUE(log.Covers(kBoard, kPath, kGoal, kLimit / 2));
}

TEST(NarrowDefenseFailureLogTest, InterruptedCheckIsRepeatedWithLargerLimit) {
  NarrowDefenseFailureLog log;
  log.Record(kBoard, kPath, kGoal, kLimit);
  EXPECT_FALSE(log.Covers(kBoard, kPath, kGoal, kLimit + 1));
}

TEST(NarrowDefenseFailureLogTest, ExhaustiveFailureIsNeverRepeated) {
  NarrowDefenseFailureLog log;
  log.Record(kBoard, kPath, kGoal, NarrowDefenseFailureLog::kExhaustive);
  EXPECT_TRUE(log.Covers(kBoard, kPath, kGoal, kLimit * 100));
}

TEST(NarrowDefenseFailureLogTest, DifferentPositionOrGoalIsNotCovered) {
  NarrowDefenseFailureLog log;
  log.Record(kBoard, kPath, kGoal, kLimit);
  EXPECT_FALSE(log.Covers(Key{0x1235}, kPath, kGoal, kLimit));
  EXPECT_FALSE(log.Covers(kBoard, Key{0x5679}, kGoal, kLimit));
  EXPECT_FALSE(log.Covers(kBoard, kPath, kGoal - 2, kLimit));
}

TEST(NarrowDefenseFailureLogTest, RecordKeepsLargestLimitPerKey) {
  NarrowDefenseFailureLog log;
  log.Record(kBoard, kPath, kGoal, kLimit);
  log.Record(kBoard, kPath, kGoal, kLimit / 4);
  EXPECT_EQ(log.Size(), 1U);
  EXPECT_TRUE(log.Covers(kBoard, kPath, kGoal, kLimit));
  log.Record(kBoard, kPath, kGoal, NarrowDefenseFailureLog::kExhaustive);
  EXPECT_EQ(log.Size(), 1U);
  EXPECT_TRUE(log.Covers(kBoard, kPath, kGoal, kLimit * 2));
}
}  // namespace komori::search
