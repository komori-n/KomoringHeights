#include "komori/common/span.hpp"

#include <type_traits>

#include <gtest/gtest.h>

namespace komori {
TEST(SpanTest, NonConstFromVector) {
  std::vector<int> vec{3, 3, 4};
  Span<int> s(vec);

  EXPECT_EQ(s.size(), 3);
  EXPECT_FALSE(s.empty());
  EXPECT_EQ(s[0], 3);
  s[1] = 5;
  EXPECT_EQ(vec[1], 5);
}

TEST(SpanTest, NonConstFromArray) {
  std::array<int, 3> arr{{3, 3, 4}};
  Span<int> s(arr);
  EXPECT_EQ(s.size(), 3);
  EXPECT_EQ(s[2], 4);
}

TEST(SpanTest, ConstFromVector) {
  const std::vector<int> vec{3, 3, 4};
  Span<const int> s(vec);
  EXPECT_EQ(s.size(), 3);
  EXPECT_EQ(s[0], 3);
}

TEST(SpanTest, ConstFromInitializerList) {
  const std::initializer_list<int> init{3, 3, 4};
  Span<const int> s(init);
  EXPECT_EQ(s.size(), 3);
  EXPECT_EQ(s[1], 3);
}

TEST(SpanTest, ConstFromNonConstSpan) {
  std::vector<int> vec{3, 3, 4};
  Span<int> nc(vec);
  Span<const int> c(nc);
  EXPECT_EQ(c.size(), nc.size());
  EXPECT_EQ(c[0], 3);
}

// 構築が許されない組み合わせのコンパイルテスト
static_assert(!std::is_constructible_v<Span<int>, const std::vector<int>&>);
static_assert(!std::is_constructible_v<Span<int>, std::initializer_list<int>>);
}  // namespace komori
