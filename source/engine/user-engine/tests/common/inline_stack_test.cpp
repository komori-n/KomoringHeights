#include "komori/common/inline_stack.hpp"

#include <memory>
#include <type_traits>

#include <gtest/gtest.h>

namespace komori {
namespace {
class LifetimeTracked {
 public:
  explicit LifetimeTracked(int value) : value_{std::make_unique<int>(value)} { ++alive_count; }
  LifetimeTracked(const LifetimeTracked& rhs) : value_{std::make_unique<int>(*rhs.value_)} {
    ++alive_count;
    ++copy_constructed_count;
  }
  LifetimeTracked(LifetimeTracked&& rhs) noexcept : value_{std::move(rhs.value_)} {
    ++alive_count;
    ++move_constructed_count;
  }
  LifetimeTracked& operator=(const LifetimeTracked&) = delete;
  LifetimeTracked& operator=(LifetimeTracked&&) = delete;
  ~LifetimeTracked() {
    --alive_count;
    ++destroyed_count;
  }

  int Value() const { return *value_; }
  const int* Data() const { return value_.get(); }

  static void Reset() {
    alive_count = 0;
    copy_constructed_count = 0;
    move_constructed_count = 0;
    destroyed_count = 0;
  }

  static inline int alive_count = 0;
  static inline int copy_constructed_count = 0;
  static inline int move_constructed_count = 0;
  static inline int destroyed_count = 0;

 private:
  std::unique_ptr<int> value_;
};

struct Immobile {
  Immobile() = default;
  Immobile(const Immobile&) = delete;
  Immobile(Immobile&&) = delete;
  Immobile& operator=(const Immobile&) = delete;
  Immobile& operator=(Immobile&&) = delete;
};

struct MoveOnly {
  MoveOnly() = default;
  MoveOnly(const MoveOnly&) = delete;
  MoveOnly(MoveOnly&&) = default;
  MoveOnly& operator=(const MoveOnly&) = delete;
  MoveOnly& operator=(MoveOnly&&) = default;
};

struct CopyOnly {
  CopyOnly() = default;
  CopyOnly(const CopyOnly&) = default;
  CopyOnly(CopyOnly&&) = delete;
  CopyOnly& operator=(const CopyOnly&) = default;
  CopyOnly& operator=(CopyOnly&&) = delete;
};

static_assert(!std::is_copy_constructible_v<InlineStack<Immobile, 2>>);
static_assert(!std::is_copy_assignable_v<InlineStack<Immobile, 2>>);
static_assert(!std::is_move_constructible_v<InlineStack<Immobile, 2>>);
static_assert(!std::is_move_assignable_v<InlineStack<Immobile, 2>>);
static_assert(!std::is_copy_constructible_v<InlineStack<MoveOnly, 2>>);
static_assert(!std::is_copy_assignable_v<InlineStack<MoveOnly, 2>>);
static_assert(std::is_move_constructible_v<InlineStack<MoveOnly, 2>>);
static_assert(std::is_move_assignable_v<InlineStack<MoveOnly, 2>>);
static_assert(std::is_copy_constructible_v<InlineStack<CopyOnly, 2>>);
static_assert(std::is_copy_assignable_v<InlineStack<CopyOnly, 2>>);
static_assert(!std::is_move_constructible_v<InlineStack<CopyOnly, 2>>);
static_assert(!std::is_move_assignable_v<InlineStack<CopyOnly, 2>>);
static_assert(std::is_trivially_copyable_v<InlineStackView<std::uint32_t, 2>>);
static_assert(sizeof(InlineStackView<std::uint32_t, 2>) <= 2 * sizeof(void*));
static_assert(!std::is_constructible_v<InlineStackView<std::uint32_t, 2>, const InlineStack<std::uint32_t, 2>&>);
}  // namespace

TEST(InlineStackTest, Constructor) {
  InlineStack<std::uint32_t, 10> stack1;
  EXPECT_TRUE(stack1.empty());

  InlineStack<std::uint32_t, 10> stack2{3, 3, 4};
  EXPECT_EQ(stack2.size(), 3);

  InlineStack<std::uint32_t, 10> stack3(stack2.begin(), stack2.end());
  EXPECT_EQ(stack3.size(), 3);
}

TEST(InlineStackTest, TriviallyCopyableSpecialMembers) {
  InlineStack<std::uint32_t, 4> src{3, 4};
  InlineStack<std::uint32_t, 4> copied{src};
  InlineStack<std::uint32_t, 4> copy_assigned;
  copy_assigned = src;

  EXPECT_EQ(copied.size(), 2);
  EXPECT_EQ(copied[0], 3);
  EXPECT_EQ(copied[1], 4);
  EXPECT_EQ(copy_assigned.size(), 2);
  EXPECT_EQ(copy_assigned[0], 3);
  EXPECT_EQ(copy_assigned[1], 4);

  InlineStack<std::uint32_t, 4> moved{std::move(copied)};
  InlineStack<std::uint32_t, 4> move_assigned;
  move_assigned = std::move(copy_assigned);

  EXPECT_TRUE(copied.empty());         // NOLINT(bugprone-use-after-move) 意図的な move 後の状態検査
  EXPECT_TRUE(copy_assigned.empty());  // NOLINT(bugprone-use-after-move) 意図的な move 後の状態検査
  EXPECT_EQ(moved.size(), 2);
  EXPECT_EQ(moved[0], 3);
  EXPECT_EQ(move_assigned.size(), 2);
  EXPECT_EQ(move_assigned[1], 4);
}

TEST(InlineStackTest, Push) {
  InlineStack<std::uint32_t, 10> stack;

  EXPECT_EQ(stack.Push(33), 0);
  EXPECT_EQ(stack.Push(4), 1);
}

TEST(InlineStackTest, Emplace) {
  InlineStack<std::pair<std::uint32_t, std::uint32_t>, 10> stack;

  EXPECT_EQ(stack.Emplace(33, 4), 0);
  EXPECT_EQ(stack.Emplace(26, 4), 1);
}

TEST(InlineStackTest, EmplaceDefaultInit) {
  struct DefaultInitialized {
    std::uint32_t value = 7;
  };
  InlineStack<DefaultInitialized, 10> stack;

  EXPECT_EQ(stack.EmplaceDefaultInit(), 0);
  EXPECT_EQ(stack.EmplaceDefaultInit(), 1);
  EXPECT_EQ(stack.size(), 2);
  EXPECT_EQ(stack[0].value, 7);
  EXPECT_EQ(stack.back().value, 7);
}

TEST(InlineStackTest, Pop) {
  InlineStack<std::uint32_t, 10> stack{3, 3, 4};

  stack.Pop();
  EXPECT_EQ(stack.size(), 2);
}

TEST(InlineStackTest, IteratorArithmetic) {
  InlineStack<std::uint32_t, 10> stack{3, 3, 4};
  auto begin = stack.begin();

  auto it1 = begin;
  EXPECT_EQ(++it1, begin + 1);
  EXPECT_EQ(it1, begin + 1);

  auto it2 = begin;
  EXPECT_EQ(it2++, begin);
  EXPECT_EQ(it2, begin + 1);

  auto it3 = begin + 1;
  EXPECT_EQ(--it3, begin);
  EXPECT_EQ(it3, begin);

  auto it4 = begin + 1;
  EXPECT_EQ(it4--, begin + 1);
  EXPECT_EQ(it4, begin);

  EXPECT_EQ(stack.end() - stack.begin(), 3);
  EXPECT_EQ(stack.begin() + 3, stack.end());
  EXPECT_EQ(3 + stack.begin(), stack.end());
  EXPECT_EQ(stack.end() - 3, stack.begin());

  auto it5 = begin;
  EXPECT_EQ(it5 += 2, begin + 2);
  EXPECT_EQ(it5, begin + 2);

  auto it6 = begin + 2;
  EXPECT_EQ(it6 -= 2, begin);
  EXPECT_EQ(it6, begin);
}

TEST(InlineStackTest, IteratorComparison) {
  InlineStack<std::uint32_t, 10> stack{3, 3, 4};

  auto it1 = stack.begin();
  auto it2 = stack.begin() + 1;

  EXPECT_TRUE(it1 == it1);
  EXPECT_FALSE(it1 == it2);

  EXPECT_FALSE(it1 != it1);
  EXPECT_TRUE(it1 != it2);

  EXPECT_TRUE(it1 < it2);
  EXPECT_FALSE(it1 < it1);

  EXPECT_TRUE(it1 <= it1);
  EXPECT_FALSE(it2 <= it1);

  EXPECT_TRUE(it2 > it1);
  EXPECT_FALSE(it1 > it1);

  EXPECT_TRUE(it1 >= it1);
  EXPECT_FALSE(it1 >= it2);
}

TEST(InlineStackTest, IteratorAccess) {
  InlineStack<std::pair<std::uint32_t, std::uint32_t>, 10> stack{{33, 4}, {26, 4}};

  auto it = stack.begin();
  EXPECT_EQ((*it).first, 33);
  EXPECT_EQ(it->second, 4);
  EXPECT_EQ(it[1].first, 26);
}

TEST(InlineStackTest, Access) {
  InlineStack<std::uint32_t, 10> stack{3, 3, 4};

  EXPECT_EQ(stack.front(), 3);
  EXPECT_EQ(stack[1], 3);
  EXPECT_EQ(stack.back(), 4);
}

TEST(IntlineStackTest, ConstAccess) {
  InlineStack<std::uint32_t, 10> stack{3, 3, 4};

  const auto& const_stack = stack;
  EXPECT_EQ(const_stack.front(), 3);
  EXPECT_EQ(const_stack[1], 3);
  EXPECT_EQ(const_stack.back(), 4);
}

TEST(InlineStackTest, Size) {
  InlineStack<std::uint32_t, 10> stack{3, 3, 4};

  EXPECT_EQ(stack.max_size(), 10);
  EXPECT_EQ(stack.size(), 3);
  EXPECT_FALSE(stack.empty());
}

TEST(InlineStackTest, Clear) {
  InlineStack<std::uint32_t, 10> stack{3, 3, 4};

  stack.clear();
  EXPECT_TRUE(stack.empty());
}

TEST(InlineStackTest, ClearAfter) {
  InlineStack<std::uint32_t, 10> stack{3, 3, 4};

  stack.clear_after(1);
  EXPECT_EQ(stack.size(), 1);
}

TEST(InlineStackTest, EmptyView) {
  const InlineStackView<std::uint32_t, 10> view;

  EXPECT_TRUE(view.empty());
  EXPECT_EQ(view.size(), 0);
  EXPECT_EQ(view.begin(), view.end());
}

TEST(InlineStackTest, View) {
  InlineStack<std::uint32_t, 10> stack{3, 3, 4};

  const auto view = ToView(stack);
  EXPECT_EQ(view.size(), 3);
  EXPECT_EQ(view[0], 3);
  EXPECT_EQ(view[1], 3);
  EXPECT_EQ(view[2], 4);
}

TEST(InlineStackTest, ViewTraversesNonTrivialElementsWithoutChangingLifetime) {
  LifetimeTracked::Reset();
  {
    InlineStack<LifetimeTracked, 4> stack;
    stack.Emplace(3);
    stack.Emplace(4);
    stack.Emplace(5);

    const auto view = ToView(stack);
    int expected = 3;
    for (const LifetimeTracked& value : view) {
      EXPECT_EQ(value.Value(), expected++);
    }
    EXPECT_EQ(view[0].Value(), 3);
    EXPECT_EQ(view[2].Value(), 5);
    EXPECT_EQ(LifetimeTracked::alive_count, 3);
    EXPECT_EQ(LifetimeTracked::copy_constructed_count, 0);
    EXPECT_EQ(LifetimeTracked::move_constructed_count, 0);
    EXPECT_EQ(LifetimeTracked::destroyed_count, 0);
  }
  EXPECT_EQ(LifetimeTracked::alive_count, 0);
  EXPECT_EQ(LifetimeTracked::destroyed_count, 3);
}

TEST(InlineStackTest, NonDefaultConstructible) {
  struct NonDefaultConstructible {
    explicit NonDefaultConstructible(int) {}
  };

  InlineStack<NonDefaultConstructible, 10> stack;
  stack.Emplace(33);
  stack.Emplace(4);
  EXPECT_EQ(stack.size(), 2);
}

TEST(InlineStackTest, CopyConstructsNonTrivialElements) {
  LifetimeTracked::Reset();
  {
    InlineStack<LifetimeTracked, 4> src;
    src.Emplace(3);
    src.Emplace(4);

    InlineStack<LifetimeTracked, 4> dst{src};

    EXPECT_EQ(dst.size(), 2);
    EXPECT_EQ(dst[0].Value(), 3);
    EXPECT_EQ(dst[1].Value(), 4);
    EXPECT_NE(dst[0].Data(), src[0].Data());
    EXPECT_NE(dst[1].Data(), src[1].Data());
    EXPECT_EQ(LifetimeTracked::copy_constructed_count, 2);
    EXPECT_EQ(LifetimeTracked::alive_count, 4);
  }
  EXPECT_EQ(LifetimeTracked::destroyed_count, 4);
  EXPECT_EQ(LifetimeTracked::alive_count, 0);
}

TEST(InlineStackTest, MoveConstructsAndDestroysNonTrivialElements) {
  LifetimeTracked::Reset();
  {
    InlineStack<LifetimeTracked, 4> src;
    src.Emplace(3);
    src.Emplace(4);
    const int* first_data = src[0].Data();

    InlineStack<LifetimeTracked, 4> dst{std::move(src)};

    EXPECT_TRUE(src.empty());  // NOLINT(bugprone-use-after-move) 意図的な move 後の状態検査
    EXPECT_EQ(dst.size(), 2);
    EXPECT_EQ(dst[0].Data(), first_data);
    EXPECT_EQ(LifetimeTracked::move_constructed_count, 2);
    EXPECT_EQ(LifetimeTracked::destroyed_count, 2);
    EXPECT_EQ(LifetimeTracked::alive_count, 2);
  }
  EXPECT_EQ(LifetimeTracked::destroyed_count, 4);
  EXPECT_EQ(LifetimeTracked::alive_count, 0);
}

TEST(InlineStackTest, CopyAssignmentDestroysExistingElements) {
  LifetimeTracked::Reset();
  {
    InlineStack<LifetimeTracked, 4> src;
    src.Emplace(3);
    src.Emplace(4);
    InlineStack<LifetimeTracked, 4> dst;
    dst.Emplace(5);

    dst = src;

    EXPECT_EQ(dst.size(), 2);
    EXPECT_EQ(dst[0].Value(), 3);
    EXPECT_EQ(dst[1].Value(), 4);
    EXPECT_NE(dst[0].Data(), src[0].Data());
    EXPECT_EQ(LifetimeTracked::copy_constructed_count, 2);
    EXPECT_EQ(LifetimeTracked::destroyed_count, 1);
    EXPECT_EQ(LifetimeTracked::alive_count, 4);
  }
  EXPECT_EQ(LifetimeTracked::destroyed_count, 5);
  EXPECT_EQ(LifetimeTracked::alive_count, 0);
}

TEST(InlineStackTest, MoveAssignmentDestroysExistingAndMovedFromElements) {
  LifetimeTracked::Reset();
  {
    InlineStack<LifetimeTracked, 4> src;
    src.Emplace(3);
    src.Emplace(4);
    const int* first_data = src[0].Data();
    InlineStack<LifetimeTracked, 4> dst;
    dst.Emplace(5);

    dst = std::move(src);

    EXPECT_TRUE(src.empty());  // NOLINT(bugprone-use-after-move) 意図的な move 後の状態検査
    EXPECT_EQ(dst.size(), 2);
    EXPECT_EQ(dst[0].Data(), first_data);
    EXPECT_EQ(LifetimeTracked::move_constructed_count, 2);
    EXPECT_EQ(LifetimeTracked::destroyed_count, 3);
    EXPECT_EQ(LifetimeTracked::alive_count, 2);
  }
  EXPECT_EQ(LifetimeTracked::destroyed_count, 5);
  EXPECT_EQ(LifetimeTracked::alive_count, 0);
}

TEST(InlineStackTest, SelfAssignmentDoesNothing) {
  LifetimeTracked::Reset();
  {
    InlineStack<LifetimeTracked, 4> stack;
    stack.Emplace(3);
    const int* data = stack[0].Data();
    auto* self = &stack;

    stack = *self;
    stack = std::move(*self);

    EXPECT_EQ(stack.size(), 1);
    EXPECT_EQ(stack[0].Data(), data);
    EXPECT_EQ(LifetimeTracked::copy_constructed_count, 0);
    EXPECT_EQ(LifetimeTracked::move_constructed_count, 0);
    EXPECT_EQ(LifetimeTracked::destroyed_count, 0);
    EXPECT_EQ(LifetimeTracked::alive_count, 1);
  }
  EXPECT_EQ(LifetimeTracked::destroyed_count, 1);
  EXPECT_EQ(LifetimeTracked::alive_count, 0);
}
}  // namespace komori
