#include "komori/search/pv/byte_bounded_state_set.hpp"

#include <cstdint>

#include <gtest/gtest.h>

namespace komori::search {
namespace {

PvValidationState State(std::uint64_t i) {
  return {static_cast<Key>(i * 0x9e3779b97f4a7c15ULL), Hand{}};
}

TEST(ByteBoundedStateSetsTest, StopsInsertingAtByteLimit) {
  constexpr std::uint64_t kLimit = 1 << 20;
  ByteBoundedStateSets<2> sets{kLimit};
  std::uint64_t inserted = 0;
  std::uint64_t i = 0;
  for (; i < 1'000'000; ++i) {
    if (!sets.Insert(i % 2, State(i))) {
      break;
    }
    ++inserted;
  }
  EXPECT_LT(i, 1'000'000U);
  EXPECT_GT(inserted, 10'000U);
  // bucket 配列の見込みは約 2 倍で、実際の素数の bucket 数との差で数 % 超えうる。
  EXPECT_LE(sets.Bytes(), kLimit + kLimit / 10);
  EXPECT_GE(sets.Bytes(), kLimit / 3);
  // 上限に達した後は、新しい局面を足せない。
  EXPECT_FALSE(sets.Insert(0, State(10'000'000)));
  EXPECT_FALSE(sets.Contains(0, State(10'000'000)));
  // 入っている局面は足し直せる。
  EXPECT_TRUE(sets.Insert(0, State(0)));
  EXPECT_TRUE(sets.Contains(0, State(0)));
  EXPECT_FALSE(sets.Contains(1, State(0)));
}

TEST(ByteBoundedStateSetsTest, NoLimitHitBelowLimit) {
  ByteBoundedStateSets<1> sets{1 << 20};
  for (std::uint64_t i = 0; i < 1000; ++i) {
    EXPECT_TRUE(sets.Insert(0, State(i)));
  }
  EXPECT_LT(sets.Bytes(), 1U << 20);
}

}  // namespace
}  // namespace komori::search
