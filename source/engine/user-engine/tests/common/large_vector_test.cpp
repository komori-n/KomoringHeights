#include "komori/common/large_vector.hpp"

#include <gtest/gtest.h>

namespace komori {
namespace {
struct ConstructionTracker {
  ConstructionTracker() noexcept : value{++constructor_calls} {}
  ~ConstructionTracker() = default;

  static std::uint32_t constructor_calls;
  std::uint32_t value;
};

std::uint32_t ConstructionTracker::constructor_calls = 0;
static_assert(!std::is_trivially_default_constructible_v<ConstructionTracker>);
static_assert(std::is_trivially_destructible_v<ConstructionTracker>);
}  // namespace

TEST(LargeVectorTest, ConstructsElements) {
  ConstructionTracker::constructor_calls = 0;

  LargeVector<ConstructionTracker> vec(3);
  EXPECT_EQ(ConstructionTracker::constructor_calls, 3);
  EXPECT_EQ(vec[0].value, 1);
  EXPECT_EQ(vec[2].value, 3);

  vec.Reallocate(2);
  EXPECT_EQ(ConstructionTracker::constructor_calls, 5);
  EXPECT_EQ(vec[0].value, 4);
  EXPECT_EQ(vec[1].value, 5);
}

TEST(LargeVectorTest, ConstructorAndResize) {
  LargeVector<int> vec(3);
  EXPECT_EQ(vec.size(), 3);
  EXPECT_EQ(vec[0], 0);
  EXPECT_EQ(vec[2], 0);
  vec[0] = 5;
  EXPECT_EQ(vec[0], 5);

  vec.Reallocate(2);
  EXPECT_EQ(vec.size(), 2);
  EXPECT_EQ(vec[0], 0);
  EXPECT_EQ(vec[1], 0);
}

TEST(LargeVectorTest, MoveConstructor) {
  LargeVector<int> vec1(2);
  vec1[1] = 7;
  LargeVector<int> vec2(std::move(vec1));
  EXPECT_EQ(vec2.size(), 2);
  EXPECT_EQ(vec2[1], 7);
  EXPECT_EQ(vec1.size(), 0);  // NOLINT(bugprone-use-after-move) 意図的な move 後の状態検査
  EXPECT_EQ(vec1.data(), nullptr);
}

TEST(LargeVectorTest, MoveAssign) {
  LargeVector<int> vec1(2);
  vec1[0] = 3;
  LargeVector<int> vec2;
  vec2 = std::move(vec1);
  EXPECT_EQ(vec2.size(), 2);
  EXPECT_EQ(vec2[0], 3);
  EXPECT_EQ(vec1.size(), 0);  // NOLINT(bugprone-use-after-move) 意図的な move 後の状態検査
  EXPECT_EQ(vec1.data(), nullptr);
}

TEST(LargeVectorTest, Resize) {
  LargeVector<int> vec;
  EXPECT_EQ(vec.size(), 0);

  vec.Reallocate(4);
  EXPECT_EQ(vec.size(), 4);
  vec[2] = 8;
  EXPECT_EQ(vec[2], 8);

  vec.Reallocate(1);
  EXPECT_EQ(vec.size(), 1);
}

TEST(LargeVectorTest, IterateAndSelfMoveAssign) {
  LargeVector<int> vec(3);
  for (std::uint32_t i = 0; i < vec.size(); ++i) {
    vec[i] = static_cast<int>(i + 1);
  }

  int sum = 0;
  for (int x : vec) {
    sum += x;
  }
  EXPECT_EQ(sum, 6);

  const LargeVector<int>& cvec = vec;
  int const_sum = 0;
  for (auto it = cvec.begin(); it != cvec.end(); ++it) {
    const_sum += *it;
  }
  EXPECT_EQ(const_sum, 6);

  LargeVector<int>& self = vec;  // 同一オブジェクトへのmove代入を-Wself-moveなしで試す
  vec = std::move(self);
  EXPECT_EQ(vec.size(), 3);
  EXPECT_NE(vec.data(), nullptr);
  for (int i = 0; i < 3; ++i) {
    EXPECT_EQ(vec[i], i + 1);
  }
}

}  // namespace komori
