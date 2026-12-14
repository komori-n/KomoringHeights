#include "komori/common/type_traits.hpp"

#include <array>
#include <cstdint>

#include <gtest/gtest.h>

namespace komori {
namespace {
struct MyTest {};

template <typename T>
class TypesTest : public ::testing::Test {};
using TypesTestTypes = ::testing::Types<int, MyTest>;
}  // namespace

TYPED_TEST_SUITE(TypesTest, TypesTestTypes);

TYPED_TEST(TypesTest, Constraints) {
  ::testing::StaticAssertTypeEq<Constraints<TypeParam>, std::nullptr_t>();
}

namespace {
struct EqStruct : DefineNotEqualByEqual<EqStruct> {
  std::int32_t val;

  explicit EqStruct(std::int32_t val) : val{val} {}

  friend bool operator==(const EqStruct& lhs, const EqStruct& rhs) { return lhs.val == rhs.val; }
};
}  // namespace

TEST(DefineNotEqualByEqual, Test) {
  EqStruct a{334}, b{264};
  EXPECT_TRUE(a != b);
  EXPECT_FALSE(a != a);
}

namespace {
struct LessStruct : DefineComparisonOperatorsByLess<LessStruct> {
  std::int32_t val;

  explicit LessStruct(std::int32_t val) : val{val} {}

  friend bool operator<(const LessStruct& lhs, const LessStruct& rhs) { return lhs.val < rhs.val; }
};
}  // namespace

TEST(DefineComparisonOperatorsByLess, LessEq) {
  LessStruct a{264}, b{334};
  EXPECT_TRUE(a <= a);
  EXPECT_TRUE(a <= b);
  EXPECT_FALSE(b <= a);
}

TEST(DefineComparisonOperatorsByLess, Greater) {
  LessStruct a{264}, b{334};
  EXPECT_FALSE(a > a);
  EXPECT_FALSE(a > b);
  EXPECT_TRUE(b > a);
}

TEST(DefineComparisonOperatorsByLess, GreaterEq) {
  LessStruct a{264}, b{334};
  EXPECT_TRUE(a >= a);
  EXPECT_FALSE(a >= b);
  EXPECT_TRUE(b >= a);
}

// IsNarrowingConversion should detect narrowing and non-narrowing cases.
static_assert(!komori::IsNarrowingConversion<int, std::int64_t>::value, "int to int64_t should not narrow");
static_assert(komori::IsNarrowingConversion<int, double>::value, "int to double should narrow");
static_assert(komori::IsNarrowingConversion<int, char>::value, "int to char should narrow");
static_assert(!komori::IsNarrowingConversion<char, int>::value, "char to int should not narrow");
}  // namespace komori
