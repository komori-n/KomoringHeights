#include <cstddef>
#include <limits>
#include <map>
#include <random>
#include <type_traits>

#include <gtest/gtest.h>

#include "komori/search/core/search_core.hpp"
#include "komori/search/pv/types/witness_context.hpp"

namespace komori::search {
namespace {

using LegacyContext = std::array<std::uint64_t, 6>;

TEST(PvWitnessContextTest, KeepsNativeValuesAndCompactOwnerSizes) {
  const PvWitnessContext context{std::numeric_limits<Key>::max(),
                                 42,
                                 kInvalidHand,
                                 Hand{std::numeric_limits<std::uint32_t>::max()},
                                 kMaxDepthFromRoot,
                                 NodeType::kOrNode};
  const LegacyContext expected{std::numeric_limits<Key>::max(),
                               42,
                               static_cast<std::uint64_t>(kInvalidHand),
                               std::numeric_limits<std::uint32_t>::max(),
                               kMaxDepthFromRoot,
                               1};
  EXPECT_EQ(context.ToArray(), expected);
  for (std::size_t i = 0; i < expected.size(); ++i) {
    EXPECT_EQ(context[i], expected[i]);
  }
  EXPECT_EQ(sizeof(PvWitnessContext), 32U);
  if constexpr (sizeof(void*) == 8) {
    EXPECT_EQ(sizeof(PvProofCertificateNode), 8U);
    EXPECT_EQ(sizeof(PvWitnessNode), 56U);
  }
}

TEST(PvWitnessContextTest, MapOrderMatchesUnsignedLexicographicArrayOrder) {
  std::mt19937_64 random{20261016};
  std::map<LegacyContext, int> legacy;
  std::map<PvWitnessContext, int> compact;
  for (int i = 0; i < 1024; ++i) {
    // 上位項目の衝突も作り、持駒・深さ・node種別まで順序を検証する。
    const Key board = random() % 3;
    const Key path = random() % 3;
    const Hand or_hand{static_cast<std::uint32_t>(random() % 3)};
    const Hand and_hand{static_cast<std::uint32_t>(random() % 3)};
    const Depth depth = (i % 7 == 0) ? -1 : static_cast<Depth>(random() % (kMaxDepthFromRoot + 1));
    const NodeType type = i % 2 == 0 ? NodeType::kAndNode : NodeType::kOrNode;
    const LegacyContext encoded{board,
                                path,
                                static_cast<std::uint64_t>(or_hand),
                                static_cast<std::uint64_t>(and_hand),
                                static_cast<std::uint64_t>(depth),
                                static_cast<std::uint64_t>(type)};
    const PvWitnessContext context{board, path, or_hand, and_hand, depth, type};
    legacy[encoded] = i;
    compact[context] = i;
  }
  ASSERT_EQ(compact.size(), legacy.size());
  auto actual = compact.begin();
  for (const auto& [key, value] : legacy) {
    ASSERT_NE(actual, compact.end());
    EXPECT_EQ(actual->first.ToArray(), key);
    EXPECT_EQ(actual->second, value);
    ++actual;
  }
  EXPECT_EQ(actual, compact.end());
}

TEST(PvWitnessContextTest, IgnoresPaddingForEqualityOrderingAndLookup) {
  static_assert(std::is_standard_layout_v<PvWitnessContext>);
  PvWitnessContext first{1, 2, Hand{3}, Hand{4}, 4000, NodeType::kOrNode};
  auto second = first;
  constexpr auto padding_begin = offsetof(PvWitnessContext, type) + sizeof(NodeType);
  ASSERT_LT(padding_begin, sizeof(PvWitnessContext));
  // paddingだけを変え、比較や辞書keyがobject表現に依存しないことを確かめる。
  auto* first_bytes = reinterpret_cast<unsigned char*>(&first);
  auto* second_bytes = reinterpret_cast<unsigned char*>(&second);
  for (std::size_t i = padding_begin; i < sizeof(PvWitnessContext); ++i) {
    first_bytes[i] = 0xA5;
    second_bytes[i] = 0x5A;
  }
  EXPECT_EQ(first, second);
  EXPECT_FALSE(first != second);
  EXPECT_FALSE(first < second);
  EXPECT_FALSE(second < first);
  EXPECT_EQ(first.ToArray(), second.ToArray());
  std::map<PvWitnessContext, int> contexts{{first, 7}};
  ASSERT_NE(contexts.find(second), contexts.end());
  EXPECT_EQ(contexts.find(second)->second, 7);
}

}  // namespace
}  // namespace komori::search
