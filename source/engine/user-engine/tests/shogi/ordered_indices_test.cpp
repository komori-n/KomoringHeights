#include "komori/shogi/ordered_indices.hpp"

#include <algorithm>
#include <array>
#include <random>
#include <vector>

#include <gtest/gtest.h>

namespace komori {
TEST(OrderedIndicesTest, Clear) {
  OrderedIndices indices;
  indices.PushBack(334);
  EXPECT_FALSE(indices.Empty());

  indices.Clear();
  EXPECT_TRUE(indices.Empty());
}

TEST(OrderedIndicesTest, PushBack) {
  OrderedIndices indices;
  indices.PushBack(2);
  indices.PushBack(6);
  indices.PushBack(4);

  EXPECT_EQ(indices.Size(), 3);
  EXPECT_EQ(indices(0), 2);
  EXPECT_EQ(indices(1), 6);
  EXPECT_EQ(indices(2), 4);
}

TEST(OrderedIndicesTest, Sort) {
  OrderedIndices indices;
  indices.PushBack(2);
  indices.PushBack(6);
  indices.PushBack(4);

  indices.Sort([](auto lhs, auto rhs) { return lhs > rhs; });
  EXPECT_EQ(indices(0), 6);
  EXPECT_EQ(indices(1), 4);
  EXPECT_EQ(indices(2), 2);
}

TEST(OrderedIndicesTest, SortAtMostTwo) {
  OrderedIndices indices;
  const auto ascending = [](auto lhs, auto rhs) { return lhs < rhs; };
  indices.Sort(ascending);
  EXPECT_TRUE(indices.Empty());
  indices.PushBack(2);
  indices.Sort(ascending);
  EXPECT_EQ(indices(0), 2);
  indices.PushBack(1);
  indices.Sort(ascending);
  EXPECT_EQ(indices(0), 1);
  EXPECT_EQ(indices(1), 2);
  indices.Sort([](auto, auto) { return false; });
  EXPECT_EQ(indices(0), 1);
  EXPECT_EQ(indices(1), 2);
}

TEST(OrderedIndicesTest, SortMatchesPreviousOrderingWithTies) {
  std::mt19937 random{12345};
  for (std::uint32_t count = 0; count <= kMaxMovesPerNode; ++count) {
    for (int trial = 0; trial < 20; ++trial) {
      InlineStack<std::uint32_t, kMaxMovesPerNode> reference;
      std::array<std::uint32_t, kMaxMovesPerNode> keys{};
      for (std::uint32_t i = 0; i < count; ++i) {
        reference.Push(i);
        keys[i] = random() % 7;
      }
      std::shuffle(reference.begin(), reference.end(), random);
      OrderedIndices indices;
      for (const auto index : reference) {
        indices.PushBack(index);
      }
      const auto compare = [&keys](auto lhs, auto rhs) { return keys[lhs] < keys[rhs]; };
#if defined(_LIBCPP_DEBUG_RANDOMIZE_UNSPECIFIED_STABILITY)
      if (count <= 16) {
        std::stable_sort(reference.begin(), reference.end(), compare);
      } else {
        std::sort(reference.begin(), reference.end(), compare);
      }
#else
      std::sort(reference.begin(), reference.end(), compare);
#endif
      indices.Sort(compare);
#if defined(_LIBCPP_DEBUG_RANDOMIZE_UNSPECIFIED_STABILITY)
      if (count > 16) {
        EXPECT_TRUE(std::is_sorted(indices.begin(), indices.end(), compare));
        EXPECT_TRUE(std::is_permutation(indices.begin(), indices.end(), reference.begin(), reference.end()));
        continue;
      }
#endif
      for (std::uint32_t i = 0; i < count; ++i) {
        ASSERT_EQ(indices(i), reference[i]) << "count=" << count << " trial=" << trial << " i=" << i;
      }
    }
  }
}

TEST(OrderedIndicesTest, SortElementAt) {
  for (std::uint32_t i = 0; i < 10; ++i) {
    for (std::uint32_t j = 0; j < 10; ++j) {
      OrderedIndices indices;
      std::vector<std::uint32_t> values;
      for (std::uint32_t i = 0; i < 10; ++i) {
        indices.PushBack(i);
        values.push_back(i);
      }

      // jをiの位置に移動する (i だけソートされていない状態を作る)
      values.erase(values.begin() + j);
      values.insert(values.begin() + i, j);

      indices.SortElementAt(i, [&values](auto lhs, auto rhs) { return values[lhs] < values[rhs]; });
      // indices は values が昇順になるようにソートされるはず
      for (std::uint32_t k = 0; k < 10; ++k) {
        EXPECT_EQ(values[indices(k)], k) << "i=" << i << " j=" << j;
      }
    }
  }
}

TEST(OrderedIndicesTest, SortElementAtPlacesBeforeTies) {
  std::mt19937 random{12345};
  for (int trial = 0; trial < 2000; ++trial) {
    const std::uint32_t count = 1 + random() % 20;
    std::array<std::uint32_t, 20> keys{};
    OrderedIndices indices;
    for (std::uint32_t i = 0; i < count; ++i) {
      keys[i] = random() % 5;
      indices.PushBack(i);
    }
    const auto compare = [&keys](auto lhs, auto rhs) { return keys[lhs] < keys[rhs]; };
    indices.Sort(compare);

    const std::uint32_t order = random() % count;
    const auto updated = indices(order);
    keys[updated] = random() % 5;
    std::vector<std::uint32_t> expected(indices.begin(), indices.end());
    expected.erase(expected.begin() + order);
    expected.insert(std::lower_bound(expected.begin(), expected.end(), updated, compare), updated);

    indices.SortElementAt(order, compare);
    for (std::uint32_t i = 0; i < count; ++i) {
      ASSERT_EQ(indices(i), expected[i]) << "trial=" << trial << " i=" << i;
    }
  }
}

TEST(OrderedIndicesTest, SortElementAtNothing) {
  OrderedIndices indices;
  indices.PushBack(1);

  // サイズ 1 の場合は何もしない（1敗）
  indices.SortElementAt(0, [](auto lhs, auto rhs) { return lhs < rhs; });
  EXPECT_EQ(indices(0), 1);
}

TEST(OrderedIndicesTest, SortElementAtTwoPreservesTieInsertionOrder) {
  for (const std::uint32_t updated : {0U, 1U}) {
    for (const auto& values : {std::array{0, 1}, std::array{1, 0}, std::array{0, 0}}) {
      OrderedIndices indices;
      indices.PushBack(0);
      indices.PushBack(1);
      indices.SortElementAt(updated, [&values](auto lhs, auto rhs) { return values[lhs] < values[rhs]; });

      const bool swapped = values[1] < values[0] || (values[0] == values[1] && updated == 1);
      EXPECT_EQ(indices(0), swapped ? 1U : 0U);
      EXPECT_EQ(indices(1), swapped ? 0U : 1U);
    }
  }
}

TEST(OrderedIndicesTest, EraseMiddle) {
  OrderedIndices indices;
  indices.PushBack(1);
  indices.PushBack(2);
  indices.PushBack(3);

  indices.Erase(2);
  EXPECT_EQ(indices.Size(), 2);
  EXPECT_EQ(indices(0), 1);
  EXPECT_EQ(indices(1), 3);
}

TEST(OrderedIndicesTest, EraseFrontBack) {
  OrderedIndices indices;
  indices.PushBack(1);
  indices.PushBack(2);
  indices.PushBack(3);

  indices.Erase(1);
  indices.Erase(3);

  EXPECT_EQ(indices.Size(), 1);
  EXPECT_EQ(indices(0), 2);
}
}  // namespace komori
